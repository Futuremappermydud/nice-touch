#pragma once
#include "common.h"

#include <csignal>
#include <spawn.h>
#include <sys/wait.h>

extern char** environ;
namespace nt {

class Process {
    pid_t pid = -1;
public:
    Process() = default;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    ~Process() { stop(); }

    void start(const std::vector<std::string>& args, int input = -1, int output = -1, bool merge_error = false) {
        require(pid < 0, "process already running");
        std::vector<char*> argv;
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        posix_spawn_file_actions_t actions;
        int result = posix_spawn_file_actions_init(&actions);
        if (result) throw std::system_error(result, std::generic_category(), "spawn setup");
        if (input >= 0) result = posix_spawn_file_actions_adddup2(&actions, input, STDIN_FILENO);
        if (!result && output >= 0) result = posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO);
        if (!result && output >= 0 && merge_error)
            result = posix_spawn_file_actions_adddup2(&actions, output, STDERR_FILENO);
        if (!result) result = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&actions);
        if (result) {
            pid = -1;
            throw std::system_error(result, std::generic_category(), args.front());
        }
    }
    std::optional<int> poll() {
        if (pid < 0) return 0;
        int status = 0;
        pid_t result;
        do { result = waitpid(pid, &status, WNOHANG); } while (result < 0 && errno == EINTR);
        if (!result) return {};
        pid = -1;
        return result < 0 ? 1 : status;
    }
    void run(const std::vector<std::string>& args) {
        start(args);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR) check(-1, "wait for " + args.front());
        }
        pid = -1;
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, args.front() + " failed");
    }
    void stop() noexcept {
        if (pid < 0) return;
        kill(pid, SIGTERM);
        const double deadline = now() + 1;
        while (!poll() && now() < deadline) sleep(.02);
        if (pid >= 0) {
            kill(pid, SIGKILL);
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            pid = -1;
        }
    }
};

class Pipe {
public:
    Fd reader, writer;
    Pipe() {
        int descriptors[2];
        check(pipe2(descriptors, O_CLOEXEC), "pipe");
        reader.reset(descriptors[0]);
        writer.reset(descriptors[1]);
    }
};
}
