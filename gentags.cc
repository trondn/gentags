#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <getopt.h>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/// Version string printed by --version.
constexpr std::string_view gentags_version = "gentags 1.0.0";

/**
 * Split a string view into a vector of substrings on a delimiter.
 *
 * Consecutive delimiters yield empty substrings; a trailing delimiter
 * does not yield a trailing empty substring.
 *
 * @param s the string to split
 * @param delim the delimiter character
 * @return the substrings of s, in order, excluding the delimiters
 */
static std::vector<std::string_view> split(std::string_view s, char delim) {
    std::vector<std::string_view> result;
    while (true) {
        const auto m = s.find(delim);
        if (m == std::string_view::npos) {
            break;
        }

        result.emplace_back(s.data(), m);
        s.remove_prefix(m + 1);
    }
    if (!s.empty()) {
        result.emplace_back(s);
    }
    return result;
}

/**
 * Trim leading and trailing whitespace from a string view.
 *
 * @param s the string to trim
 * @return the trimmed view into s
 */
static std::string_view trim(std::string_view s) {
    while (!s.empty() &&
           std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

/**
 * A single tagged release of a repository, as extracted from one
 * manifest file.
 */
struct Entry {
    Entry(std::string_view v, std::string_view n, std::string_view s)
        : version(v), name(n), sha1(s) {
    }
    std::string version; ///< The release version (manifest file stem).
    std::string name; ///< The repository (project) name.
    std::string sha1; ///< The revision the release was cut from.
};

/// All discovered entries, keyed by repository name.
std::unordered_map<std::string, std::vector<Entry>> repos;

/// The manifest directory to scan, set from --manifests.
std::filesystem::path dir;

/// Repositories looked for in the manifests when ~/.gentags does not
/// specify any "projects".
const std::unordered_set<std::string> default_projects = {"tlm",
                                                          "subjson",
                                                          "phosphor",
                                                          "sigar",
                                                          "platform",
                                                          "kv_engine",
                                                          "couchstore",
                                                          "forestdb",
                                                          "magma"};

/// Repositories to look for in the manifests; anything else is ignored.
std::unordered_set<std::string> include = default_projects;

/// Deleter that closes a FILE* opened with fopen(), for use with
/// unique_file_stream_ptr.
struct FileStreamDeleter {
    void operator()(FILE* fp) {
        fclose(fp);
    }
};
/// An owning FILE* that is closed automatically when it goes out of scope.
using unique_file_stream_ptr = std::unique_ptr<FILE, FileStreamDeleter>;

/**
 * Read an entire file into memory.
 *
 * Retries short reads until the file is fully read or a genuine I/O
 * error or end-of-file is encountered.
 *
 * @param path the file to read
 * @return the full contents of the file
 * @throws std::system_error if the file cannot be opened, or a read
 *         error occurs
 */
std::string load_file(const std::filesystem::path& path) {
    unique_file_stream_ptr fp(fopen(path.string().c_str(), "rb"));
    if (!fp) {
        throw std::system_error(
                errno,
                std::system_category(),
                std::format("Failed to open {}", path.string()));
    }

    auto size = file_size(path);
    std::string content;
    content.resize(size);

    std::size_t total = 0;
    while (total < content.size()) {
        auto nbytes = fread(content.data() + total,
                             sizeof(char),
                             content.size() - total,
                             fp.get());
        total += nbytes;
        if (nbytes == 0) {
            if (std::ferror(fp.get())) {
                throw std::system_error(
                        errno,
                        std::system_category(),
                        "Failed to read from file");
            }
            break; // EOF reached before filling the buffer.
        }
    }
    content.resize(total);
    return content;
}

/**
 * Expand a leading '~' and any "$HOME" occurrences in a path-like
 * configuration value to the given home directory.
 *
 * @param value the value to expand
 * @param home the home directory to substitute
 * @return the expanded value
 */
static std::string expand_home(std::string_view value, std::string_view home) {
    std::string result(value);

    if (result == "~") {
        result = std::string(home);
    } else if (result.starts_with("~/")) {
        result = std::string(home) + result.substr(1);
    }

    constexpr std::string_view placeholder = "$HOME";
    std::size_t pos = 0;
    while ((pos = result.find(placeholder, pos)) != std::string::npos) {
        result.replace(pos, placeholder.size(), home);
        pos += home.size();
    }
    return result;
}

/**
 * Add the repository names in a comma separated list to a set.
 *
 * Whitespace around each name is ignored, as are empty names.
 *
 * @param projects the set to add the names to
 * @param value the comma separated list of names
 */
static void add_projects(std::unordered_set<std::string>& projects,
                         std::string_view value) {
    for (auto project : split(value, ',')) {
        project = trim(project);
        if (!project.empty()) {
            projects.emplace(project);
        }
    }
}

/// Settings that can be read from ~/.gentags, see load_config().
struct Config {
    std::filesystem::path manifests;
    bool have_manifests = false;
    bool push = false;
    /// Repositories to tag; only meaningful if have_projects is set.
    std::unordered_set<std::string> projects;
    bool have_projects = false;
};

/**
 * Read ~/.gentags, if present, and parse its keyword=value lines.
 *
 * Recognised keywords are "manifests", "push" and "projects". The
 * value of "projects" is a comma separated list of repository names;
 * the key may be given multiple times, and the lists are combined.
 * Blank lines and
 * lines starting with '#' are ignored; unrecognised keywords and
 * malformed lines produce a warning on stderr but do not abort
 * parsing.
 *
 * @return the parsed configuration, or a default-constructed one if
 *         $HOME is not set or ~/.gentags does not exist
 */
Config load_config() {
    Config config;
    const char* home = std::getenv("HOME");
    if (!home) {
        return config;
    }

    auto path = std::filesystem::path(home) / ".gentags";
    if (!std::filesystem::exists(path)) {
        return config;
    }

    auto content = load_file(path);
    for (auto line : split(content, '\n')) {
        line = trim(line);
        if (line.empty() || line.starts_with('#')) {
            continue;
        }

        auto eq = line.find('=');
        if (eq == std::string_view::npos) {
            std::println(stderr,
                         "warning: ignoring malformed line in {}: {}",
                         path.string(),
                         line);
            continue;
        }

        auto key = trim(line.substr(0, eq));
        auto value = trim(line.substr(eq + 1));

        if (key == "manifests") {
            config.manifests = expand_home(value, home);
            config.have_manifests = true;
        } else if (key == "push") {
            config.push = value == "1" || value == "true" || value == "yes";
        } else if (key == "projects") {
            config.have_projects = true;
            add_projects(config.projects, value);
        } else {
            std::println(stderr,
                         "warning: unknown key '{}' in {}, ignoring",
                         key,
                         path.string());
        }
    }

    return config;
}

/**
 * Scan the manifest directory for released manifests and populate
 * repos with the project entries found in them.
 *
 * Only regular files whose name (without extension) starts with a
 * digit and has a major version of 7 or higher are considered.
 * Within those, only <project> lines naming a repository listed in
 * include, without an explicit path= attribute, and with a
 * revision= attribute, are recorded.
 */
void process() {
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file()) {
            auto version = entry.path().filename().stem().string();
            if (version.empty() ||
                !std::isdigit(static_cast<unsigned char>(version.front())) ||
                std::stoi(version) < 7) {
                continue;
            }

            auto content = load_file(entry.path());
            auto lines = split(content, '\n');
            for (auto& line : lines) {
                if (!line.contains("project") || !line.contains("name=") ||
                    line.contains("path=")) {
                    continue;
                }

                auto tokens = split(line, ' ');
                std::string_view name;
                std::string_view revision;
                constexpr std::string_view name_prefix = "name=\"";
                constexpr std::string_view revision_prefix = "revision=\"";
                for (const auto& token : tokens) {
                    if (token.starts_with(name_prefix) &&
                        token.size() > name_prefix.size()) {
                        name = token.substr(name_prefix.size());
                        name.remove_suffix(1);
                    } else if (token.starts_with(revision_prefix) &&
                               token.size() > revision_prefix.size()) {
                        revision = token.substr(revision_prefix.size());
                        revision.remove_suffix(1);
                    }
                }

                std::string nm(name);
                if (!include.contains(nm)) {
                    continue;
                }

                if (revision.empty()) {
                    std::println(
                            stderr,
                            "warning: no revision found for {} in {}, skipping",
                            nm,
                            entry.path().string());
                    continue;
                }

                repos[nm].emplace_back(version, name, revision);
            }
        }
    }
}

/**
 * Print usage instructions to stdout.
 *
 * @param prog the program name to display, typically argv[0]
 */
void print_usage(std::string_view prog) {
    std::println(R"X(Usage: {} --manifests <dir> [options]

Generate a script that tags released repositories based on Couchbase
manifest files found in <dir>. The generated script itself accepts an
optional --push argument to also push the created tags, so it can be
rerun with --push later without regenerating it, e.g.:

    {} --manifests <dir> > tag.sh
    ./tag.sh          # create the tags locally
    ./tag.sh --push   # (re)run and also push the tags

Passing --push to {} instead makes pushing the default in the
generated script (it can still be overridden by running the script
itself with --push), which is useful for piping the output straight
into bash for immediate execution:

    {} --manifests <dir> --push | bash

Options:
  -m, --manifests <dir>  Directory containing the manifest XML files
                         (required, unless set in ~/.gentags)
  -p, --push             Make the generated script push tags by default
  -P, --projects <list>  Comma separated list of repositories to tag
                         (may be repeated; replaces the list from
                         ~/.gentags and the built-in default)
  -h, --help             Show this help text and exit
  -v, --version          Show version information and exit

Configuration:
  Defaults for --manifests, --push and --projects can be set in
  ~/.gentags using keyword=value lines, e.g.:

    manifests=$HOME/manifest/released/couchbase-server
    push=true
    projects=kv_engine,platform,couchstore

  A leading ~ or any $HOME in the manifests value is expanded to the
  actual home directory (e.g. ~/manifest/... also works).

  projects is a comma separated list, and may be given on several
  lines (the lists are combined). If it is not set, the following
  repositories are tagged:
    tlm, subjson, phosphor, sigar, platform, kv_engine, couchstore,
    forestdb, magma

  Command line options override ~/.gentags.

Requirements:
  Running the generated script with --push pushes tags over
  ssh://review.couchbase.org, so git must be configured to rewrite that
  URL to include your username and the Gerrit port, e.g.:

    git config --global url."ssh://YOUR_USERNAME@review.couchbase.org:29418/".insteadOf "ssh://review.couchbase.org/"

Example:
    cd my/couchbase/repo
    gentags --manifests=$HOME/manifest/released/couchbase-server > gentags.sh
    ./gentags.sh --push

  Or skip the intermediate script and push immediately:
    cd my/couchbase/repo
    gentags --manifests=$HOME/manifest/released/couchbase-server --push | bash
)X",
                 prog,
                 prog,
                 prog,
                 prog);
}

/**
 * Entry point. Parses command line options and, on success, prints a
 * bash script (to stdout) that tags and pushes the released
 * repositories found under the --manifests directory.
 *
 * @param argc the argument count
 * @param argv the argument vector; must include --manifests <dir> and
 *        no positional arguments
 * @return EXIT_SUCCESS, or EXIT_FAILURE if the arguments are invalid
 */
int main(int argc, char** argv) {
    static constexpr struct option long_options[] = {
            {"help", no_argument, nullptr, 'h'},
            {"version", no_argument, nullptr, 'v'},
            {"manifests", required_argument, nullptr, 'm'},
            {"push", no_argument, nullptr, 'p'},
            {"projects", required_argument, nullptr, 'P'},
            {nullptr, 0, nullptr, 0},
    };

    auto config = load_config();
    bool have_manifests = config.have_manifests;
    bool push = config.push;
    if (have_manifests) {
        dir = config.manifests;
    }
    if (config.have_projects) {
        include = std::move(config.projects);
    }
    bool have_cli_projects = false;
    std::unordered_set<std::string> cli_projects;

    int opt;
    while ((opt = getopt_long(argc, argv, "hvm:pP:", long_options, nullptr)) !=
           -1) {
        switch (opt) {
        case 'h':
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        case 'v':
            std::println("{}", gentags_version);
            return EXIT_SUCCESS;
        case 'm':
            dir = optarg;
            have_manifests = true;
            break;
        case 'p':
            push = true;
            break;
        case 'P':
            add_projects(cli_projects, optarg);
            have_cli_projects = true;
            break;
        default:
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (!have_manifests) {
        std::println(stderr, "error: --manifests is required");
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (have_cli_projects) {
        if (cli_projects.empty()) {
            std::println(stderr,
                         "error: --projects requires at least one "
                         "repository name");
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
        include = std::move(cli_projects);
    }

    if (optind < argc) {
        std::println(stderr, "error: unexpected argument '{}'", argv[optind]);
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    process();
    std::println("#! /bin/bash");
    std::println("push={}", push ? 1 : 0);
    std::println(R"X(if [ "$1" = "--push" ]; then
    push=1
fi
)X");
    for (const auto& [project, entries] : repos) {
        std::println("echo Inspect {}", project);
        std::println("cd {}", project);
        std::println("created_tag=0");
        for (auto& entry : entries) {
            std::print(R"X(
if [ ! $(git tag -l "v{}") ]
then
     echo creating tag v{}
     git tag -a "v{}" -m "{} release ({})" {}
     created_tag=1
fi
)X",
                       entry.version,
                       entry.version,
                       entry.version,
                       entry.version,
                       entry.name,
                       entry.sha1);
        }

        std::println(R"X(
if [ "$push" = "1" ]
then
    if [ "$created_tag" = "1" ]
    then
        git push ssh://review.couchbase.org/{} --tags
    else
        echo "Everything up-to-date"
    fi
fi)X",
                     project);
        std::println("cd ..");
    }

    return 0;
}

