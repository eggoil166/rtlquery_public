#include "process.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace rtlquery {
namespace {
using Clock = std::chrono::steady_clock;

// NOT ACTUALLY SECURE (ONLY LIMITS RESOURCE USAGE)
void apply_child_rlimits(const ProcLimits& limits) {
    auto set = [](int resource, rlim_t value) {
        rlimit rl{value, value};
        setrlimit(resource, &rl);
    };
    if (limits.cpu_sec > 0) {
        set(RLIMIT_CPU, static_cast<rlim_t>(limits.cpu_sec));
    }
    if (limits.max_address_space_mb > 0) {
        set(RLIMIT_AS, static_cast<rlim_t>(limits.max_address_space_mb) * 1024 * 1024);
    }
    set(RLIMIT_CORE, 0);
    set(RLIMIT_FSIZE, static_cast<rlim_t>(2048) * 1024 * 1024);
}

// kills a process groupp by pgid
int kill_group(pid_t pgid) {
    if (pgid <= 1) {
        errno = EINVAL;
        return -1;
    }
    if (kill(-pgid, SIGKILL) == -1) {
        return -1;
    }
    return 0;
}

// syscall to write to stderror (avoiding deadlock from allocator locks)
void emit_raw(const char* msg) {
    for (std::size_t off = 0, len = std::strlen(msg); off < len;) {
        const ssize_t n = write(STDERR_FILENO, msg + off, len - off);
        if (n <= 0) {
            break;
        }
        off += static_cast<std::size_t>(n);
    }
}

// strerror() isn't async-safe (convert errno to decimal representation)
void emit_errno(int err) {
    char buf[16];
    int i = static_cast<int>(sizeof(buf));
    buf[--i] = '\0';
    if (err == 0) {
        buf[--i] = '0';
    }
    for (int v = err < 0 ? -err : err; v > 0 && i > 0; v /= 10) {
        buf[--i] = static_cast<char>('0' + (v % 10));
    }
    emit_raw(buf + i);
}
} // namespace

ProcResult run_process(
    const std::vector<std::string>& args,
    const fs::path& cwd
) {
    return run_process(args, cwd, ProcLimits{});
}

ProcResult run_process(
    const std::vector<std::string>& args,
    const fs::path& cwd,
    const ProcLimits& limits
) {
    if (args.empty()) {
        return {-1, "internal error: empty process args", ""};
    }

    // initialize before doing any fork()
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    int pipefd[2];

    // O_CLOEXEC ensures EOF visibility from terminated process
    if (pipe2(pipefd, O_CLOEXEC) == -1) {
        return {-1, std::string{"pipe failed: "} + std::strerror(errno), ""};
    }

    pid_t pid = fork();

    if (pid == -1) {
        close(pipefd[0]);
        close(pipefd[1]);
        return {-1, std::string{"fork failed: "} + std::strerror(errno), ""};
    }

    if (pid == 0) {
        setpgid(0, 0);
        apply_child_rlimits(limits);
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        if (chdir(cwd.c_str()) == -1) {
            // ensure write doesn't change errno
            const int err = errno;
            emit_raw("rtlq: chdir failed, errno=");
            emit_errno(err);
            emit_raw("\n");
            _exit(127);
        }

        execvp(argv[0], argv.data());
        // ibid
        const int err = errno;
        emit_raw("rtlq: execvp failed for ");
        emit_raw(argv[0]);
        emit_raw(", errno=");
        emit_errno(err);
        emit_raw("\n");
        _exit(127);
    }

    // ensure pg is formed (thus forked process can be safely killed)
    setpgid(pid, pid);
    close(pipefd[1]);

    const int wall_sec = limits.wall_sec > 0 ? limits.wall_sec : 24 * 3600;
    const auto deadline = Clock::now() + std::chrono::seconds(wall_sec);
    const long output_cap = limits.max_output_bytes > 0 ? limits.max_output_bytes : (1L << 30);

    std::string output;
    std::string limit_reason;
    std::array<char, 65536> buffer{};
    bool truncated = false;

    while (true) {
        const auto now = Clock::now();
        if (now >= deadline) {
            limit_reason = "wall-clock limit exceeded (" +
                std::to_string(wall_sec) + "s)";
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        pollfd pfd{pipefd[0], POLLIN, 0};
        const int rc = poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining.count(), 60'000)));
        if (rc == 0) {
            continue; // re-check the deadline
        }
        if (rc < 0) {
            // non-bugged os interrupt
            if (errno == EINTR) {
                continue;
            }
            output += std::string{"poll failed: "} + std::strerror(errno) + "\n";
            break;
        }

        const ssize_t n = read(pipefd[0], buffer.data(), buffer.size());
        if (n > 0) {
            if (!truncated) {
                const long room = output_cap - static_cast<long>(output.size());
                if (n <= room) {
                    output.append(buffer.data(), static_cast<std::size_t>(n));
                } else {
                    if (room > 0) {
                        output.append(buffer.data(), static_cast<std::size_t>(room));
                    }
                    output += "\n[output truncated at limit]\n";
                    truncated = true;
                    limit_reason = "output limit exceeded (" +
                        std::to_string(output_cap) + " bytes)";
                    break;
                }
            }
        } else if (n == 0) {
            break; // every writer closed the pipe
        } else if (errno == EINTR) {
            continue;
        } else {
            output += std::string{"read failed: "} + std::strerror(errno) + "\n";
            break;
        }
    }
    close(pipefd[0]);

    if (!limit_reason.empty()) {
        if (kill_group(pid) == -1) {
            if (errno != ESRCH) {
                output += std::string{"Warning: failed to kill pg: "} + std::strerror(errno) + "\n";
            }
        }
    }

    // Rreap child with grace period
    int status = 0;
    const auto reap_deadline = Clock::now() + std::chrono::seconds(limit_reason.empty() ? 10 : 2);
    bool reaped = false;
    while (Clock::now() < reap_deadline) {
        const pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) {
            reaped = true;
            break;
        }
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return {-1, output + std::string{"waitpid failed: "} + std::strerror(errno), limit_reason};
        }
        usleep(50'000);
    }
    if (!reaped) {
        if (limit_reason.empty()) {
            limit_reason = "child failed to exit after closing its pipe";
        }
        if (kill_group(pid) == -1) {
            if (errno != ESRCH) {
                output += std::string{"Warning: failed to kill pg: "} + std::strerror(errno) + "\n";
            }
        }
        pid_t wait_result;
        do {
            wait_result = waitpid(pid, &status, 0);
        } while (wait_result == -1 && errno == EINTR);
        if (wait_result == -1) {
            return {-1, output + std::string{"waitpid failed: "} + std::strerror(errno), limit_reason};
        }
    }

    if (!limit_reason.empty()) {
        return {-1, output + "\n[" + limit_reason + "]\n", limit_reason};
    }
    if (WIFEXITED(status)) {
        return {WEXITSTATUS(status), output, ""};
    }
    if (WIFSIGNALED(status)) {
        return {128 + WTERMSIG(status), output +
                "\n[terminated by signal " + std::to_string(WTERMSIG(status)) + "]\n",
                ""};
    }
    return {-1, output + "process ended abnormally", ""};
}
} // namespace rtlquery
