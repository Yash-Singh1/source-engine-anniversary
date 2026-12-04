// Fault reports in a file: a game started from Steam has no terminal, so its stderr (where
// the reports are printed) is lost, and macOS stops writing crash reports after a while.
#include "x86bridge.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <crt_externs.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr size_t KeepLogs = 10;

char log_path[1024];
std::atomic<bool> have_path{};
std::atomic<int> report_fd{-1};
std::atomic<bool> started{};

void write_all(int fd, const char *text, size_t size) {
    while (size) {
        const ssize_t n = write(fd, text, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        text += n;
        size -= size_t(n);
    }
}

void write_text(int fd, const char *text) { write_all(fd, text, strlen(text)); }

// Older reports in <dir> beyond the newest KeepLogs - 1, so this run's makes KeepLogs.
void prune(const std::string &dir) {
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::pair<time_t, std::string>> logs;
    while (const dirent *e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.size() < 5 || name.compare(name.size() - 4, 4, ".log") != 0) continue;
        struct stat st {};
        if (stat((dir + "/" + name).c_str(), &st) == 0 && S_ISREG(st.st_mode)) logs.emplace_back(st.st_mtime, name);
    }
    closedir(d);
    if (logs.size() < KeepLogs) return;
    std::sort(logs.begin(), logs.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    for (size_t i = KeepLogs - 1; i < logs.size(); ++i) unlink((dir + "/" + logs[i].second).c_str());
}

} // namespace

extern "C" void x86b_set_crash_log(const char *path) {
    have_path.store(false);
    if (!path || !*path || std::strlen(path) >= sizeof(log_path)) return;
    std::strcpy(log_path, path);
    have_path.store(true);
}

extern "C" int x86b_set_crash_log_for(const char *game) {
    std::string dir;
    if (const char *over = getenv("X86B_CRASH_LOG_DIR"); over && *over) {
        dir = over;
    } else if (const char *home = getenv("HOME"); home && *home) {
        dir = std::string(home) + "/Library/Logs/x86bridge";
    } else {
        return -1;
    }
    if (const char *home = getenv("HOME"); home && dir.rfind(std::string(home) + "/Library/Logs/", 0) == 0) {
        mkdir((std::string(home) + "/Library/Logs").c_str(), 0755);
    }
    if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) return -1;
    prune(dir);
    std::string name = game && *game ? game : "game";
    for (char &c : name) {
        if (c == '/' || c == ':' || c < ' ') c = '_';
    }
    char stamp[32];
    const time_t now = time(nullptr);
    struct tm local {};
    localtime_r(&now, &local);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);
    const std::string path = dir + "/" + name + "-" + stamp + "-" + std::to_string(getpid()) + ".log";
    x86b_set_crash_log(path.c_str());
    return 0;
}

extern "C" const char *x86b_crash_log_path(void) { return have_path.load() ? log_path : nullptr; }

// Async-signal-safe: open, write and the process arguments only.
extern "C" void x86b_crash_report(void) {
    if (started.exchange(true) || !have_path.load()) return;
    const int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    write_text(fd, "x86bridge fault report\nprocess:");
    char **argv = *_NSGetArgv();
    for (int i = 0, argc = *_NSGetArgc(); argv && i < argc; ++i) {
        write_text(fd, " ");
        write_text(fd, argv[i]);
    }
    write_text(fd, "\n\n");
    report_fd.store(fd);
    static constexpr char note[] = "x86bridge: this report is also in ";
    write_all(2, note, sizeof(note) - 1);
    write_text(2, log_path);
    write_text(2, "\n");
}

extern "C" int x86b_crash_log_fd(void) { return report_fd.load(); }

extern "C" void x86b_crash_log_text(const char *text, size_t size) {
    if (const int fd = report_fd.load(); fd >= 0) write_all(fd, text, size);
}

extern "C" void x86b_crash_log_line(const char *line) {
    if (const int fd = report_fd.load(); fd >= 0) {
        write_text(fd, "x86bridge: ");
        write_text(fd, line);
        write_text(fd, "\n");
    }
}
