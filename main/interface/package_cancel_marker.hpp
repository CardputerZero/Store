/*
 * SPDX-FileCopyrightText: 2026 M5Stack Technology CO LTD
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include <cerrno>
#include <string>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace appstore {

inline std::string package_cancel_marker_path(const std::string &pending_path)
{
    const size_t slash = pending_path.find_last_of('/');
    if (slash == std::string::npos) return "package-cancel";
    if (slash == 0) return "/package-cancel";
    return pending_path.substr(0, slash) + "/package-cancel";
}

inline bool package_cancel_requested(const std::string &pending_path,
                                     const std::string &transaction_id)
{
    if (pending_path.empty() || transaction_id.empty()) return false;
    const std::string path = package_cancel_marker_path(pending_path);
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        info.st_size <= 0 || info.st_size > 256) {
        ::close(fd);
        return false;
    }
    char buffer[257] = {};
    const ssize_t count = ::read(fd, buffer, sizeof(buffer) - 1);
    ::close(fd);
    if (count <= 0) return false;
    std::string content(buffer, static_cast<size_t>(count));
    while (!content.empty() &&
           (content.back() == '\n' || content.back() == '\r' ||
            content.back() == ' ' || content.back() == '\t')) {
        content.pop_back();
    }
    return content == transaction_id;
}

inline bool write_package_cancel_marker(const std::string &pending_path,
                                        const std::string &transaction_id)
{
    if (pending_path.empty() || transaction_id.empty()) return false;
    const std::string path = package_cancel_marker_path(pending_path);
    const int fd = ::open(path.c_str(),
                          O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) return false;
    struct stat info {};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
        ::ftruncate(fd, 0) != 0) {
        ::close(fd);
        return false;
    }
    const std::string content = transaction_id + "\n";
    size_t offset = 0;
    while (offset < content.size()) {
        const ssize_t written = ::write(fd, content.data() + offset, content.size() - offset);
        if (written > 0) {
            offset += static_cast<size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        ::close(fd);
        return false;
    }
    ::close(fd);
    return true;
}

inline void clear_package_cancel_marker(const std::string &pending_path)
{
    if (pending_path.empty()) return;
    const std::string path = package_cancel_marker_path(pending_path);
    ::unlink(path.c_str());
}

inline bool sudo_result_needs_cancel_marker(bool timed_out, bool cancelled, bool exec_failed)
{
    (void)cancelled;
    (void)exec_failed;
    return timed_out;
}

} // namespace appstore
