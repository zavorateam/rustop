// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <string>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace FreeBSD::Zfs::Process {

	class ScopedFd {
		int fd;
	public:
		explicit ScopedFd(const int fd) : fd(fd) {}
		~ScopedFd() { reset(); }
		ScopedFd(const ScopedFd&) = delete;
		ScopedFd& operator=(const ScopedFd&) = delete;
		int get() const { return fd; }
		void reset() {
			if (fd >= 0) {
				close(fd);
				fd = -1;
			}
		}
		void reset(const int replacement) {
			reset();
			fd = replacement;
		}
	};

	inline bool move_fd_above_stdio(ScopedFd& descriptor) {
		if (descriptor.get() > STDERR_FILENO) return true;
		const int replacement = fcntl(descriptor.get(), F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
		if (replacement == -1) return false;
		descriptor.reset(replacement);
		return true;
	}

	class ChildProcess {
		pid_t pid;
	public:
		explicit ChildProcess(const pid_t pid) : pid(pid) {}
		~ChildProcess() {
			if (pid > 0) {
				kill(pid, SIGKILL);
				int status{};
				while (waitpid(pid, &status, 0) == -1 and errno == EINTR) {}
			}
		}
		ChildProcess(const ChildProcess&) = delete;
		ChildProcess& operator=(const ChildProcess&) = delete;
		bool wait(int& status) {
			pid_t result;
			do result = waitpid(pid, &status, 0);
			while (result == -1 and errno == EINTR);
			if (result != pid) {
				if (result == -1 and errno == ECHILD) pid = -1;
				return false;
			}
			pid = -1;
			return true;
		}
	};

	// Execute a utility with an explicit argv. No shell is involved.
	inline std::string run_command(const char* executable, char* const argv[]) {
		int pipefd[2];
#if defined(__FreeBSD__) || defined(__linux__)
		if (pipe2(pipefd, O_CLOEXEC) == -1) return {};
#else
		if (pipe(pipefd) == -1) return {};
		for (const int fd : pipefd) {
			if (fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) {
				close(pipefd[0]);
				close(pipefd[1]);
				return {};
			}
		}
#endif
		ScopedFd read_pipe(pipefd[0]);
		ScopedFd write_pipe(pipefd[1]);
		// Keep pipe descriptors away from stdin/stdout/stderr so child file
		// actions cannot accidentally close the redirected stdout descriptor.
		if (not move_fd_above_stdio(read_pipe) or not move_fd_above_stdio(write_pipe)) return {};

		posix_spawn_file_actions_t actions;
		int error = posix_spawn_file_actions_init(&actions);
		if (error != 0) return {};
		error = posix_spawn_file_actions_addclose(&actions, read_pipe.get());
		if (error == 0) error = posix_spawn_file_actions_adddup2(&actions, write_pipe.get(), STDOUT_FILENO);
		if (error == 0) error = posix_spawn_file_actions_addclose(&actions, write_pipe.get());

		posix_spawnattr_t attributes;
		bool attributes_initialized = false;
		if (error == 0) {
			error = posix_spawnattr_init(&attributes);
			attributes_initialized = error == 0;
		}
		if (error == 0) {
			sigset_t child_signal_mask;
			sigemptyset(&child_signal_mask);
			error = posix_spawnattr_setsigmask(&attributes, &child_signal_mask);
			if (error == 0) error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK);
		}

		pid_t pid{};
		if (error == 0) error = posix_spawn(&pid, executable, &actions, &attributes, argv, environ);
		if (attributes_initialized) posix_spawnattr_destroy(&attributes);
		posix_spawn_file_actions_destroy(&actions);
		write_pipe.reset();
		if (error != 0) return {};
		ChildProcess child(pid);

		std::string output;
		char buffer[4096];
		int read_error = 0;
		for (;;) {
			const ssize_t bytes = read(read_pipe.get(), buffer, sizeof(buffer));
			if (bytes > 0) output.append(buffer, static_cast<size_t>(bytes));
			else if (bytes < 0 and errno == EINTR) continue;
			else {
				if (bytes < 0) read_error = errno;
				break;
			}
		}
		read_pipe.reset();

		int status{};
		if (not child.wait(status)) return {};
		if (read_error != 0 or not WIFEXITED(status) or WEXITSTATUS(status) != 0) return {};
		return output;
	}

} // namespace FreeBSD::Zfs::Process
