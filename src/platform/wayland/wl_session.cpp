#include "emboss/backend.hpp"

#include "core/log.hpp"
#include "platform/wayland/wl_server.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace emboss {
namespace {

using wayland::WlServer;

std::atomic<uint64_t> gSocketCounter{0};

std::string lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_executable_file(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return false;
    if (!S_ISREG(st.st_mode)) return false;
    return access(path.c_str(), X_OK) == 0;
}

bool find_in_path(const std::string& name, std::string& resolved) {
    if (name.empty()) return false;
    if (name.find('/') != std::string::npos) {
        if (!is_executable_file(name)) return false;
        resolved = name;
        return true;
    }
    const char* pathEnv = std::getenv("PATH");
    if (!pathEnv) return false;
    std::string paths = pathEnv;
    size_t start = 0;
    while (start <= paths.size()) {
        const size_t colon = paths.find(':', start);
        std::string dir = paths.substr(start, colon == std::string::npos ? std::string::npos
                                                                        : colon - start);
        if (dir.empty()) dir = ".";
        std::string candidate = dir + "/" + name;
        if (is_executable_file(candidate)) {
            resolved = candidate;
            return true;
        }
        if (colon == std::string::npos) break;
        start = colon + 1;
    }
    return false;
}

std::vector<std::string> split_desktop_exec(const std::string& line) {
    std::vector<std::string> tokens;
    std::string cur;
    bool inToken = false;
    bool inSingle = false;
    bool inDouble = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (inSingle) {
            if (c == '\'') inSingle = false;
            else cur.push_back(c);
            inToken = true;
            continue;
        }
        if (inDouble) {
            if (c == '"') {
                inDouble = false;
            } else if (c == '\\' && i + 1 < line.size()) {
                const char n = line[++i];
                if (n == '"' || n == '\\' || n == '$' || n == '`') cur.push_back(n);
                else {
                    cur.push_back(c);
                    cur.push_back(n);
                }
            } else {
                cur.push_back(c);
            }
            inToken = true;
            continue;
        }
        if (c == '\\' && i + 1 < line.size()) {
            cur.push_back(line[++i]);
            inToken = true;
            continue;
        }
        if (c == '\'') {
            inSingle = true;
            inToken = true;
            continue;
        }
        if (c == '"') {
            inDouble = true;
            inToken = true;
            continue;
        }
        if (c == ' ' || c == '\t') {
            if (inToken) {
                tokens.push_back(cur);
                cur.clear();
                inToken = false;
            }
            continue;
        }
        cur.push_back(c);
        inToken = true;
    }
    if (inToken) tokens.push_back(cur);
    return tokens;
}

std::string strip_field_codes(const std::string& token) {
    std::string out;
    for (size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '%' && i + 1 < token.size()) {
            const char n = token[i + 1];
            if (n == '%') out.push_back('%');
            ++i;  // drop the field code
            continue;
        }
        out.push_back(token[i]);
    }
    return out;
}

struct DesktopEntry {
    std::string name;
    std::string exec;
    std::vector<std::string> argv;
    bool valid = false;
};

DesktopEntry parse_desktop_file(const std::string& path) {
    DesktopEntry entry;
    std::ifstream in(path);
    if (!in) return entry;
    std::string line;
    bool inMain = false;
    bool inSection = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.front() == '[') {
            inSection = line == "[Desktop Entry]";
            if (inMain && !inSection) break;
            continue;
        }
        if (!inSection) continue;
        inMain = true;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if (key == "Name" && entry.name.empty()) entry.name = value;
        else if (key == "Exec" && entry.exec.empty()) entry.exec = value;
        else if (key == "Hidden" && value == "true") return entry;
        else if (key == "NoDisplay" && value == "true") return entry;
    }
    if (entry.exec.empty()) return entry;
    std::vector<std::string> tokens = split_desktop_exec(entry.exec);
    for (const std::string& token : tokens) {
        if (!token.empty() && token[0] == '%') continue;  // standalone field code
        std::string cleaned = strip_field_codes(token);
        if (!cleaned.empty()) entry.argv.push_back(std::move(cleaned));
    }
    entry.valid = !entry.argv.empty();
    return entry;
}

std::vector<std::string> application_dirs() {
    std::vector<std::string> dirs;
    auto addUnique = [&dirs](const std::string& dir) {
        if (dir.empty()) return;
        if (std::find(dirs.begin(), dirs.end(), dir) == dirs.end()) dirs.push_back(dir);
    };
    const char* dataHome = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    if (dataHome && *dataHome) addUnique(std::string(dataHome) + "/applications");
    if (home && *home) addUnique(std::string(home) + "/.local/share/applications");
    const char* dataDirs = std::getenv("XDG_DATA_DIRS");
    std::string dirsEnv = (dataDirs && *dataDirs) ? dataDirs : "/usr/local/share:/usr/share";
    size_t start = 0;
    while (start <= dirsEnv.size()) {
        const size_t colon = dirsEnv.find(':', start);
        std::string dir = dirsEnv.substr(start, colon == std::string::npos
                                                    ? std::string::npos
                                                    : colon - start);
        if (!dir.empty()) addUnique(dir + "/applications");
        if (colon == std::string::npos) break;
        start = colon + 1;
    }
    addUnique("/usr/share/applications");
    return dirs;
}

bool find_desktop_exec(const std::string& target, std::vector<std::string>& argv) {
    namespace fs = std::filesystem;
    // Explicit .desktop path.
    if (target.find('/') != std::string::npos && target.size() > 8 &&
        target.compare(target.size() - 8, 8, ".desktop") == 0) {
        DesktopEntry entry = parse_desktop_file(target);
        if (entry.valid) {
            argv = entry.argv;
            return true;
        }
        return false;
    }
    const std::string lowerTarget = lower_ascii(target);
    const bool wantsDesktopSuffix = lowerTarget.size() > 8 &&
                                    lowerTarget.compare(lowerTarget.size() - 8, 8, ".desktop") == 0;
    const std::string desktopId =
        wantsDesktopSuffix ? target.substr(0, target.size() - 8) : target;

    std::vector<std::string> dirs = application_dirs();
    // Fast path: <id>.desktop.
    for (const std::string& dir : dirs) {
        std::error_code ec;
        const std::string path = dir + "/" + desktopId + ".desktop";
        if (fs::exists(path, ec)) {
            DesktopEntry entry = parse_desktop_file(path);
            if (entry.valid) {
                argv = entry.argv;
                return true;
            }
        }
    }
    // Slow path: match Name or Exec basename against the requested target.
    for (const std::string& dir : dirs) {
        std::error_code ec;
        std::vector<std::string> files;
        for (const auto& it : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!it.is_regular_file(ec)) continue;
            const std::string name = it.path().filename().string();
            if (name.size() > 8 && name.compare(name.size() - 8, 8, ".desktop") == 0) {
                files.push_back(it.path().string());
            }
        }
        if (ec) continue;
        std::sort(files.begin(), files.end());
        for (const std::string& path : files) {
            DesktopEntry entry = parse_desktop_file(path);
            if (!entry.valid) continue;
            bool match = false;
            const std::string stem = lower_ascii(
                fs::path(path).filename().string().substr(0, fs::path(path).filename().string().size() - 8));
            if (stem == lowerTarget) match = true;
            if (!match && lower_ascii(entry.name) == lowerTarget) match = true;
            if (!match) {
                std::string execBase = fs::path(entry.argv[0]).filename().string();
                if (lower_ascii(execBase) == lowerTarget) match = true;
            }
            if (match) {
                argv = entry.argv;
                return true;
            }
        }
    }
    return false;
}

bool resolve_launch(const AppSpec& spec, std::vector<std::string>& argv, std::string& error) {
    if (spec.target.empty()) {
        error = "empty application name";
        return false;
    }
    std::string exe;
    if (find_in_path(spec.target, exe)) {
        argv.push_back(exe);
        argv.insert(argv.end(), spec.args.begin(), spec.args.end());
        return true;
    }
    std::vector<std::string> desktopArgv;
    if (find_desktop_exec(spec.target, desktopArgv) && !desktopArgv.empty()) {
        std::string resolved;
        if (find_in_path(desktopArgv[0], resolved)) {
            desktopArgv[0] = resolved;
        } else if (desktopArgv[0].find('/') == std::string::npos) {
            error = "application not found: " + spec.target + " (desktop entry runs '" +
                    desktopArgv[0] + "')";
            return false;
        } else if (!is_executable_file(desktopArgv[0])) {
            error = "application not found: " + desktopArgv[0];
            return false;
        }
        argv = std::move(desktopArgv);
        argv.insert(argv.end(), spec.args.begin(), spec.args.end());
        return true;
    }
    error = "application not found: " + spec.target;
    return false;
}

bool ensure_runtime_dir(std::string& dir, std::string& error) {
    const char* env = std::getenv("XDG_RUNTIME_DIR");
    if (env && *env) {
        struct stat st {};
        if (stat(env, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
            access(env, W_OK | X_OK) == 0) {
            dir = env;
            return true;
        }
    }
    char fallback[128];
    std::snprintf(fallback, sizeof(fallback), "/tmp/emboss-runtime-%u",
                  static_cast<unsigned>(getuid()));
    struct stat st {};
    if (lstat(fallback, &st) == 0) {
        if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) != 0) {
            error = std::string("refusing to use insecure runtime directory ") + fallback;
            return false;
        }
    } else if (mkdir(fallback, 0700) != 0 && errno != EEXIST) {
        error = std::string("could not create runtime directory ") + fallback + ": " +
                std::strerror(errno);
        return false;
    }
    // libwayland reads XDG_RUNTIME_DIR when creating the listening socket.
    setenv("XDG_RUNTIME_DIR", fallback, 1);
    dir = fallback;
    return true;
}

std::vector<std::string> build_child_environment(const std::string& socketName,
                                                 const std::string& runtimeDir) {
    std::vector<std::string> env;
    static const char* const kDropped[] = {
        "WAYLAND_DISPLAY",  "DISPLAY",       "GDK_BACKEND",
        "QT_QPA_PLATFORM",  "SDL_VIDEODRIVER", "ELECTRON_OZONE_PLATFORM_HINT",
        "MOZ_ENABLE_WAYLAND", "XDG_SESSION_TYPE", "XDG_RUNTIME_DIR",
    };
    if (environ) {
        for (char** e = environ; *e; ++e) {
            std::string kv = *e;
            const size_t eq = kv.find('=');
            const std::string key = eq == std::string::npos ? kv : kv.substr(0, eq);
            bool drop = false;
            for (const char* dropped : kDropped) {
                if (key == dropped) {
                    drop = true;
                    break;
                }
            }
            if (!drop) env.push_back(std::move(kv));
        }
    }
    env.push_back("WAYLAND_DISPLAY=" + socketName);
    env.push_back("XDG_RUNTIME_DIR=" + runtimeDir);
    env.push_back("XDG_SESSION_TYPE=wayland");
    // Force toolkits onto the Wayland backend; DISPLAY is deliberately removed so
    // apps cannot silently fall back to the host X server.
    env.push_back("GDK_BACKEND=wayland");
    env.push_back("QT_QPA_PLATFORM=wayland");
    env.push_back("SDL_VIDEODRIVER=wayland");
    env.push_back("ELECTRON_OZONE_PLATFORM_HINT=wayland");
    env.push_back("MOZ_ENABLE_WAYLAND=1");
    return env;
}

long long ms_since(std::chrono::steady_clock::time_point start) {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now() - start).count();
}

class WaylandSession final : public IAppSession {
public:
    WaylandSession(AppSpec spec, SessionCallbacks callbacks)
        : spec_(std::move(spec)), callbacks_(std::move(callbacks)) {}

    ~WaylandSession() override { stop(); }

    void start() override {
        auto fail = [this](std::string message) {
            if (!stopping_) {
                log_line("wayland backend start failed: %s", message.c_str());
                if (callbacks_.on_error) callbacks_.on_error(std::move(message));
            }
        };
        if (running_ || stopped_) return;
        running_ = true;
        if (viewport_.width <= 0 || viewport_.height <= 0) {
            running_ = false;
            fail("invalid viewport");
            return;
        }
        std::string error;
        if (!ensure_runtime_dir(runtimeDir_, error)) {
            running_ = false;
            fail(error);
            return;
        }
        std::vector<std::string> launchArgv;
        if (!resolve_launch(spec_, launchArgv, error)) {
            running_ = false;
            fail(error);
            return;
        }
        for (int attempt = 0; attempt < 4; ++attempt) {
            const uint64_t id = ++gSocketCounter;
            socketName_ = "emboss-" + std::to_string(getpid()) + "-" + std::to_string(id);
            server_ = std::make_unique<WlServer>();
            server_->on_frame = [this](Frame&& frame) {
                if (!stopping_ && callbacks_.on_frame) callbacks_.on_frame(std::move(frame));
            };
            if (server_->init(viewport_.width, viewport_.height, socketName_, error)) break;
            server_.reset();
            if (attempt == 3) {
                running_ = false;
                fail("could not create Wayland compositor: " + error);
                return;
            }
        }
        server_->start();
        if (!launch_child(launchArgv, error)) {
            server_->stop();
            server_.reset();
            socketName_.clear();
            running_ = false;
            fail(error);
            return;
        }
        launchTime_ = std::chrono::steady_clock::now();
        monitor_ = std::thread([this]() { monitor_loop(); });
        log_line("wayland session started socket=%s target=%s pid=%d viewport=%dx%d",
                 socketName_.c_str(), launchArgv.empty() ? "" : launchArgv[0].c_str(),
                 int(pid_), viewport_.width, viewport_.height);
    }

    void set_viewport(Viewport viewport) override {
        if (viewport.width <= 0 || viewport.height <= 0) return;
        viewport_ = viewport;
        if (running_ && !stopping_ && server_) {
            server_->resize(viewport.width, viewport.height);
        }
    }

    void dispatch(const InputEvent& event) override {
        if (stopping_ || !running_ || !server_) return;
        if (const auto* key = std::get_if<KeyEvent>(&event)) {
            server_->key_event(*key);
        } else if (const auto* pointer = std::get_if<PointerEvent>(&event)) {
            server_->pointer_event(*pointer);
        }
    }

    void stop() override {
        if (stopped_) return;
        stopped_ = true;
        stopping_ = true;
        if (monitor_.joinable()) monitor_.join();

        if (pid_ > 0 && childAlive_) {
            terminate_child();
        }
        if (server_) {
            server_->stop();
            server_.reset();
        }
        if (!socketName_.empty() && !runtimeDir_.empty()) {
            const std::string path = runtimeDir_ + "/" + socketName_;
            unlink(path.c_str());
        }
        socketName_.clear();
        running_ = false;
    }

private:
    bool launch_child(const std::vector<std::string>& launchArgv, std::string& error) {
        std::vector<std::string> argvStorage = launchArgv;
        if (argvStorage.empty()) {
            error = "empty command line";
            return false;
        }
        std::vector<char*> argv;
        argv.reserve(argvStorage.size() + 1);
        for (std::string& s : argvStorage) argv.push_back(s.data());
        argv.push_back(nullptr);

        std::vector<std::string> envStorage = build_child_environment(socketName_, runtimeDir_);
        std::vector<char*> envp;
        envp.reserve(envStorage.size() + 1);
        for (std::string& s : envStorage) envp.push_back(s.data());
        envp.push_back(nullptr);

        int errPipe[2];
        if (pipe2(errPipe, O_CLOEXEC) != 0) {
            error = std::string("pipe: ") + std::strerror(errno);
            return false;
        }
        const pid_t pid = fork();
        if (pid < 0) {
            error = std::string("fork: ") + std::strerror(errno);
            ::close(errPipe[0]);
            ::close(errPipe[1]);
            return false;
        }
        if (pid == 0) {
            // Child: only async-signal-safe calls until execve().
            setpgid(0, 0);
            struct sigaction dfl {};
            dfl.sa_handler = SIG_DFL;
            sigemptyset(&dfl.sa_mask);
            dfl.sa_flags = 0;
            static const int kResetSignals[] = {SIGPIPE, SIGINT,  SIGTERM, SIGHUP,
                                                SIGQUIT, SIGWINCH, SIGCHLD};
            for (int sig : kResetSignals) sigaction(sig, &dfl, nullptr);
            sigset_t empty;
            sigemptyset(&empty);
            sigprocmask(SIG_SETMASK, &empty, nullptr);
            const int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, 0);
                dup2(devnull, 1);
                dup2(devnull, 2);
                if (devnull > 2) close(devnull);
            }
            execve(argv[0], argv.data(), envp.data());
            const int e = errno;
            ssize_t ignored = write(errPipe[1], &e, sizeof(e));
            (void)ignored;
            _exit(127);
        }
        ::close(errPipe[1]);
        int childErr = 0;
        ssize_t n = 0;
        do {
            n = ::read(errPipe[0], &childErr, sizeof(childErr));
        } while (n < 0 && errno == EINTR);
        ::close(errPipe[0]);
        if (n > 0) {
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            error = "could not launch " + launchArgv[0] + ": " + std::strerror(childErr);
            return false;
        }
        // Also put the child into its own process group from this side to avoid
        // racing with the child's setpgid().
        setpgid(pid, pid);
        pid_ = pid;
        childAlive_ = true;
        childReaped_ = false;
        return true;
    }

    void terminate_child() {
        if (pid_ <= 0) return;
        log_line("wayland session terminating child pid=%d", int(pid_));
        kill(-pid_, SIGTERM);
        kill(pid_, SIGTERM);
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        bool exited = false;
        while (std::chrono::steady_clock::now() < deadline) {
            int status = 0;
            const pid_t r = waitpid(pid_, &status, WNOHANG);
            if (r == pid_) {
                exited = true;
                break;
            }
            if (r < 0 && errno != EINTR) break;
            usleep(10 * 1000);
        }
        if (!exited) {
            kill(-pid_, SIGKILL);
            kill(pid_, SIGKILL);
            int status = 0;
            while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
            }
        }
        childAlive_ = false;
        childReaped_ = true;
    }

    void monitor_loop() {
        using namespace std::chrono;
        const auto start = steady_clock::now();
        bool sawWindow = false;
        steady_clock::time_point exitTime{};
        bool haveExitTime = false;
        while (!stopping_) {
            usleep(50 * 1000);
            if (stopping_) break;

            if (childAlive_ && pid_ > 0) {
                int status = 0;
                const pid_t r = waitpid(pid_, &status, WNOHANG);
                if (r == pid_) {
                    childAlive_ = false;
                    childReaped_ = true;
                    childStatus_ = status;
                    exitTime = steady_clock::now();
                    haveExitTime = true;
                    log_line("wayland child pid=%d exited status=0x%x", int(pid_), status);
                }
            }

            const bool hasWindow = server_ && server_->has_window();
            if (hasWindow && !sawWindow) {
                sawWindow = true;
                log_line("wayland first window appeared after %lld ms",
                         ms_since(launchTime_));
            }
            if (server_ && server_->window_closed()) {
                log_line("wayland window closed");
                if (!stopping_ && callbacks_.on_closed) callbacks_.on_closed();
                break;
            }
            if (!sawWindow) {
                if (!childAlive_ && childReaped_ && haveExitTime) {
                    // Give wrappers a moment to hand off to a grandchild that may
                    // still create the window (e.g. launcher scripts).
                    if (hasWindow) continue;
                    if (steady_clock::now() - exitTime > milliseconds(1500)) {
                        std::string msg = "the application exited before opening a window";
                        if (WIFEXITED(childStatus_)) {
                            msg += " (exit status " + std::to_string(WEXITSTATUS(childStatus_)) +
                                   ")";
                        } else if (WIFSIGNALED(childStatus_)) {
                            msg += " (killed by signal " +
                                   std::to_string(WTERMSIG(childStatus_)) + ")";
                        }
                        log_line("wayland launch failed: %s", msg.c_str());
                        if (!stopping_ && callbacks_.on_error) callbacks_.on_error(msg);
                        break;
                    }
                } else if (steady_clock::now() - start > seconds(30)) {
                    const std::string msg =
                        "the application did not open a window within 30 seconds";
                    log_line("wayland launch failed: %s", msg.c_str());
                    if (!stopping_ && callbacks_.on_error) callbacks_.on_error(msg);
                    break;
                }
            }
        }
    }

    AppSpec spec_;
    SessionCallbacks callbacks_;
    Viewport viewport_;
    std::unique_ptr<WlServer> server_;
    std::string runtimeDir_;
    std::string socketName_;
    std::thread monitor_;
    pid_t pid_ = 0;
    std::atomic<bool> stopping_{false};
    bool stopped_ = false;
    bool running_ = false;
    bool childAlive_ = false;
    bool childReaped_ = false;
    int childStatus_ = 0;
    std::chrono::steady_clock::time_point launchTime_{};
};

class WaylandBackend final : public IBackend {
public:
    const char* name() const override { return "wayland"; }
    std::unique_ptr<IAppSession> open(const AppSpec& spec,
                                       SessionCallbacks callbacks) override {
        return std::make_unique<WaylandSession>(spec, std::move(callbacks));
    }
};

}  // namespace

std::unique_ptr<IBackend> make_wayland_backend() {
    return std::make_unique<WaylandBackend>();
}

int platform_helper_main(int, char**) { return -1; }

}  // namespace emboss
