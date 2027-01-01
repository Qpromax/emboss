#include "platform/macos/mac_shared_display.hpp"

#include "core/log.hpp"
#include "platform/macos/mac_util.hpp"
#include "platform/macos/mac_virtual_display.hpp"

#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <spawn.h>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

extern char** environ;

namespace emboss {
namespace {

using Clock = std::chrono::steady_clock;

// Shared display identities are separate from the 1..8 per-session fallback slots.
constexpr uint32_t kSharedSerialBase = 9;

std::string shared_socket_path() {
    return emboss_cache_dir() + "/displayd.sock";
}

std::string shared_lock_path() {
    return emboss_cache_dir() + "/displayd.lock";
}

bool fill_sockaddr(const std::string& path, sockaddr_un& address) {
    if (path.size() >= sizeof(address.sun_path)) return false;
    std::memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, path.c_str(), path.size());
    return true;
}

int connect_daemon() {
    sockaddr_un address;
    if (!fill_sockaddr(shared_socket_path(), address)) return -1;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    (void)::fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool write_all(int fd, const char* data, size_t size) {
    size_t sent = 0;
    while (sent < size) {
        const ssize_t n = ::send(fd, data + sent, size - sent, 0);
        if (n > 0) {
            sent += size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool read_line(int fd, std::string& line, double timeoutSeconds) {
    line.clear();
    const auto deadline =
        Clock::now() + std::chrono::duration_cast<Clock::duration>(
                           std::chrono::duration<double>(timeoutSeconds));
    char byte = 0;
    while (line.size() < 512) {
        const auto now = Clock::now();
        if (now >= deadline) return false;
        const long remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd pfd{fd, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, int(std::max<long>(1, remaining)));
        if (ready < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (ready == 0) continue;
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
        const ssize_t n = ::recv(fd, &byte, 1, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        if (byte == '\n') {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            return true;
        }
        line.push_back(byte);
    }
    return false;
}

bool spawn_daemon() {
    const std::string path = executable_path();
    if (path.empty()) return false;
    char arg0[] = "--display-daemon";
    std::vector<char*> argv = {const_cast<char*>(path.c_str()), arg0, nullptr};
    pid_t child = 0;
    return ::posix_spawn(&child, path.c_str(), nullptr, nullptr, argv.data(), environ) == 0;
}

}  // namespace

SharedDisplayClient::~SharedDisplayClient() {
    release();
}

void SharedDisplayClient::release() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    displayID_ = 0;
}

bool SharedDisplayClient::acquire(int scale, int paneWidthPoints, int paneHeightPoints,
                                  std::string& error) {
    release();
    if (scale != 1 && scale != 2) {
        error = "invalid display scale";
        return false;
    }
    if (paneWidthPoints <= 0 || paneHeightPoints <= 0) {
        error = "invalid pane size";
        return false;
    }

    int fd = connect_daemon();
    if (fd < 0) {
        if (!spawn_daemon()) {
            error = "could not start display service";
            return false;
        }
        for (int i = 0; i < 60 && fd < 0; ++i) {
            ::usleep(50 * 1000);
            fd = connect_daemon();
        }
    }
    if (fd < 0) {
        error = "display service did not start";
        return false;
    }

    char request[160];
    const int requestLength = std::snprintf(request, sizeof(request), "ACQUIRE %d %d %d\n", scale,
                                             paneWidthPoints, paneHeightPoints);
    if (requestLength <= 0 || size_t(requestLength) >= sizeof(request) ||
        !write_all(fd, request, size_t(requestLength))) {
        ::close(fd);
        error = "could not send display request";
        return false;
    }

    std::string line;
    if (!read_line(fd, line, 20.0)) {
        ::close(fd);
        error = "timed out waiting for the display service";
        return false;
    }
    if (line.rfind("ERR ", 0) == 0) {
        ::close(fd);
        error = line.substr(4);
        return false;
    }
    unsigned int displayID = 0, responseScale = 0;
    int width = 0, height = 0;
    if (std::sscanf(line.c_str(), "OK %u %d %d %u", &displayID, &width, &height,
                    &responseScale) != 4 ||
        displayID == 0 || int(responseScale) != scale) {
        ::close(fd);
        error = "invalid response from the display service";
        return false;
    }
    fd_ = fd;
    displayID_ = displayID;
    error.clear();
    return true;
}

namespace mac {
namespace {

volatile sig_atomic_t g_daemon_stop = 0;

void daemon_signal(int) {
    g_daemon_stop = 1;
}

struct LeaseClient {
    int fd = -1;
    std::string input;
    int acquiredScale = 0;
};

struct DisplaySlot {
    int scale = 0;
    std::unique_ptr<VirtualDisplay> display;
    int leases = 0;
};

std::pair<double, double> largest_physical_screen_points() {
    CGDirectDisplayID ids[32];
    uint32_t count = 0;
    double maxWidth = 0, maxHeight = 0;
    if (CGGetActiveDisplayList(32, ids, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
            if (CGDisplayVendorNumber(ids[i]) == kVirtualDisplayVendorID &&
                CGDisplayModelNumber(ids[i]) == kVirtualDisplayProductID) {
                continue;
            }
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(ids[i]);
            if (mode) {
                maxWidth = std::max(maxWidth, double(CGDisplayModeGetWidth(mode)));
                maxHeight = std::max(maxHeight, double(CGDisplayModeGetHeight(mode)));
                CFRelease(mode);
            } else {
                const CGRect bounds = CGDisplayBounds(ids[i]);
                maxWidth = std::max(maxWidth, double(bounds.size.width));
                maxHeight = std::max(maxHeight, double(bounds.size.height));
            }
        }
    }
    return {maxWidth, maxHeight};
}

bool ensure_slot(DisplaySlot*& slot, std::unique_ptr<DisplaySlot> (&slots)[3], int scale,
                 std::string& error) {
    if (slots[scale]) {
        slot = slots[scale].get();
        return true;
    }
    const auto screen = largest_physical_screen_points();
    const int minW = scale == 2 ? 800 : 320;
    const int minH = scale == 2 ? 600 : 240;
    const int logicalW = std::max(minW, int(std::ceil(screen.first)));
    const int logicalH = std::max(minH, int(std::ceil(screen.second)) + kTopPad);
    const uint32_t serial = kSharedSerialBase + uint32_t(scale - 1);
    auto candidate = std::make_unique<DisplaySlot>();
    candidate->scale = scale;
    candidate->display = std::make_unique<VirtualDisplay>();
    std::string createError;
    bool created = false;
    // A previous daemon's display can linger briefly in WindowServer. Keep retrying
    // the same serial so the number of ColorSync identities stays small.
    for (int attempt = 0; attempt < 60; ++attempt) {
        if (candidate->display->create_with_serial(serial, logicalW, logicalH, scale,
                                                   createError)) {
            created = true;
            break;
        }
        ::usleep(100 * 1000);
    }
    if (!created) {
        error = "could not create shared display: " + createError;
        return false;
    }
    log_line("shared display created scale=%d serial=%u logical=%dx%d id=%u", scale, serial,
             logicalW, logicalH, candidate->display->display_id());
    slots[scale] = std::move(candidate);
    slot = slots[scale].get();
    return true;
}

}  // namespace

int run_display_daemon() {
    (void)::setsid();
    std::signal(SIGHUP, SIG_IGN);
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGTERM, daemon_signal);
    std::signal(SIGINT, daemon_signal);
    const int devNull = ::open("/dev/null", O_RDWR);
    if (devNull >= 0) {
        ::dup2(devNull, STDIN_FILENO);
        ::dup2(devNull, STDOUT_FILENO);
        ::dup2(devNull, STDERR_FILENO);
        if (devNull > STDERR_FILENO) ::close(devNull);
    }

    // Acquire the per-user lock before touching the socket so a losing daemon can
    // never unlink the socket of the daemon that owns the lock.
    const int lockFD = ::open(shared_lock_path().c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lockFD < 0) return 1;
    if (::flock(lockFD, LOCK_EX | LOCK_NB) != 0) {
        ::close(lockFD);
        return 0;
    }

    const std::string socketPath = shared_socket_path();
    sockaddr_un address;
    if (!fill_sockaddr(socketPath, address)) {
        ::close(lockFD);
        return 1;
    }
    ::unlink(socketPath.c_str());
    const int listenFD = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listenFD < 0) {
        ::close(lockFD);
        return 1;
    }
    if (::bind(listenFD, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listenFD, 16) != 0) {
        ::close(listenFD);
        ::close(lockFD);
        return 1;
    }
    ::chmod(socketPath.c_str(), 0600);
    (void)::fcntl(listenFD, F_SETFD, FD_CLOEXEC);
    (void)::fcntl(listenFD, F_SETFL, ::fcntl(listenFD, F_GETFL, 0) | O_NONBLOCK);
    log_line("shared display daemon started socket=%s", socketPath.c_str());

    double idleSeconds = 300.0;
    if (const char* raw = std::getenv("EMBOSS_DISPLAY_IDLE_SECONDS")) {
        const double value = std::atof(raw);
        if (value >= 0) idleSeconds = value;
    }

    std::unordered_map<int, LeaseClient> clients;
    std::unique_ptr<DisplaySlot> slots[3];
    int totalLeases = 0;
    auto idleSince = Clock::now();
    bool everHadDisplay = false;

    while (g_daemon_stop == 0) {
        std::vector<pollfd> pollFDs;
        pollFDs.push_back(pollfd{listenFD, POLLIN, 0});
        std::vector<int> order;
        order.reserve(clients.size());
        for (const auto& entry : clients) {
            pollFDs.push_back(pollfd{entry.first, POLLIN, 0});
            order.push_back(entry.first);
        }
        const int ready = ::poll(pollFDs.data(), nfds_t(pollFDs.size()), 500);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready > 0 && (pollFDs[0].revents & POLLIN)) {
            for (;;) {
                const int clientFD = ::accept(listenFD, nullptr, nullptr);
                if (clientFD < 0) break;
                (void)::fcntl(clientFD, F_SETFD, FD_CLOEXEC);
                LeaseClient client;
                client.fd = clientFD;
                clients.emplace(clientFD, std::move(client));
            }
        }

        for (size_t i = 0; ready > 0 && i < order.size(); ++i) {
            const short revents = pollFDs[i + 1].revents;
            if (!(revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) continue;
            const int fd = order[i];
            auto found = clients.find(fd);
            if (found == clients.end()) continue;
            char buffer[4096];
            const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                if (found->second.acquiredScale != 0) {
                    const int scale = found->second.acquiredScale;
                    if (slots[scale]) {
                        slots[scale]->leases = std::max(0, slots[scale]->leases - 1);
                    }
                    --totalLeases;
                    if (totalLeases == 0) idleSince = Clock::now();
                }
                ::close(fd);
                clients.erase(found);
                continue;
            }
            LeaseClient& client = found->second;
            client.input.append(buffer, size_t(n));
            for (;;) {
                const size_t newline = client.input.find('\n');
                if (newline == std::string::npos) break;
                std::string line = client.input.substr(0, newline);
                client.input.erase(0, newline + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();

                if (line.rfind("ACQUIRE ", 0) == 0) {
                    int scale = 0, paneW = 0, paneH = 0;
                    if (std::sscanf(line.c_str(), "ACQUIRE %d %d %d", &scale, &paneW, &paneH) != 3 ||
                        (scale != 1 && scale != 2) || paneW <= 0 || paneH <= 0) {
                        const char reply[] = "ERR invalid acquire request\n";
                        (void)write_all(fd, reply, sizeof(reply) - 1);
                        continue;
                    }
                    if (client.acquiredScale != 0) {
                        const char reply[] = "ERR lease already held\n";
                        (void)write_all(fd, reply, sizeof(reply) - 1);
                        continue;
                    }
                    DisplaySlot* slot = nullptr;
                    std::string error;
                    if (!ensure_slot(slot, slots, scale, error)) {
                        const std::string reply = "ERR " + error + "\n";
                        (void)write_all(fd, reply.data(), reply.size());
                        continue;
                    }
                    everHadDisplay = true;
                    if (paneW > slot->display->width() ||
                        paneH + kTopPad > slot->display->height()) {
                        const char reply[] = "ERR pane exceeds shared display size\n";
                        (void)write_all(fd, reply, sizeof(reply) - 1);
                        continue;
                    }
                    slot->leases++;
                    ++totalLeases;
                    client.acquiredScale = scale;
                    char reply[128];
                    const int length = std::snprintf(
                        reply, sizeof(reply), "OK %u %d %d %d\n",
                        slot->display->display_id(), slot->display->width(),
                        slot->display->height(), scale);
                    if (length > 0 && size_t(length) < sizeof(reply)) {
                        (void)write_all(fd, reply, size_t(length));
                    }
                    log_line("shared display lease scale=%d id=%u leases=%d", scale,
                             slot->display->display_id(), slot->leases);
                } else {
                    const char reply[] = "ERR unknown command\n";
                    (void)write_all(fd, reply, sizeof(reply) - 1);
                }
            }
        }

        if (totalLeases == 0) {
            const double idleFor =
                std::chrono::duration<double>(Clock::now() - idleSince).count();
            if (!everHadDisplay) {
                if (idleFor >= 10.0) break;
            } else if (idleFor >= idleSeconds) {
                break;
            }
        }
    }

    log_line("shared display daemon exiting");
    for (auto& entry : clients) ::close(entry.first);
    for (auto& slot : slots) {
        if (slot) slot->display.reset();
        slot.reset();
    }
    ::close(listenFD);
    ::unlink(socketPath.c_str());
    ::close(lockFD);
    return 0;
}

}  // namespace mac
}  // namespace emboss
