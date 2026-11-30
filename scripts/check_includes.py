#!/usr/bin/env python3
"""Include hygiene check: every POSIX/STL symbol a .cpp uses must have its
header included — directly, or through a *project* header it includes.

Why this exists: glibc's headers include each other generously, so code that
forgets <unistd.h> (access, F_OK, close, ...) compiles fine on a Linux host and
then fails on Android, where bionic's headers are stricter. The NDK build
catches it, but only after a full CI run; this catches it in a second.

Not a full IWYU — a table of the symbols this project actually uses. Add a row
when a new one shows up. Exit status 1 if anything is missing.
"""
import re
import sys
from pathlib import Path

import os

SRC = Path(os.environ.get("YAY_SRC") or Path(__file__).resolve().parent.parent / "src")

# header -> identifiers (matched as whole words, outside comments/strings)
NEEDS = {
    "unistd.h": "access close read write fork execvp execlp dup2 getpid unlink ftruncate chdir setsid _exit "
                "F_OK STDIN_FILENO STDOUT_FILENO STDERR_FILENO pipe2 getppid usleep sleep",
    "fcntl.h": "open fcntl O_RDONLY O_WRONLY O_RDWR O_CREAT O_CLOEXEC O_NONBLOCK O_TRUNC O_APPEND "
               "F_SETLK F_GETLK F_WRLCK F_UNLCK F_GETFL F_SETFL flock",
    "poll.h": "poll pollfd POLLIN POLLERR POLLHUP",
    "sys/wait.h": "waitpid WIFEXITED WEXITSTATUS",
    "sys/stat.h": "umask mkdir fstat",
    "sys/resource.h": "setpriority getpriority PRIO_PROCESS",
    "sys/prctl.h": "prctl PR_SET_PDEATHSIG",
    "sys/socket.h": "socket bind recv AF_NETLINK SOCK_RAW SOCK_CLOEXEC SOCK_NONBLOCK MSG_DONTWAIT",
    "sys/inotify.h": "inotify_init1 inotify_add_watch inotify_rm_watch IN_CLOSE_WRITE IN_MOVED_TO",
    "dirent.h": "opendir readdir closedir",
    "net/if.h": "if_indextoname IFF_UP IFF_RUNNING IF_NAMESIZE",
    "ifaddrs.h": "getifaddrs freeifaddrs ifaddrs",
    "netinet/in.h": "sockaddr_in sockaddr_in6 in6_addr",
    "arpa/inet.h": "ntohl htonl inet_pton",
    "linux/netlink.h": "sockaddr_nl nlmsghdr NETLINK_ROUTE",
    "linux/rtnetlink.h": "RTMGRP_LINK RTM_NEWLINK RTM_NEWADDR ifaddrmsg ifinfomsg",
    "csignal|signal.h": "sigaction sigemptyset kill SIGTERM SIGHUP SIGINT SIGKILL SIGPIPE SIG_IGN sig_atomic_t",
    "cerrno|errno.h": "errno EINTR EAGAIN ENOBUFS ENOENT EWOULDBLOCK",
    "cstdio|stdio.h": "snprintf puts fputs fprintf printf rename FILE",
    "cstring|string.h": "strcmp strlen memcpy strncmp strerror",
    "cstdlib|stdlib.h": "strtol atoi getenv",
    "cctype|ctype.h": "isspace isdigit isalpha isalnum islower tolower toupper",
    "climits|limits.h": "INT_MAX",
    "algorithm": "std::min std::max std::clamp std::find_if std::any_of std::all_of std::sort "
                 "std::unique std::count_if std::find std::replace",
    "charconv": "std::from_chars",
    "chrono": "std::chrono",
    "functional": "std::function",
    "fstream": "std::ifstream std::ofstream",
    "sstream": "std::ostringstream std::istringstream",
    "map": "std::map",
    "set": "std::set",
    "optional": "std::optional std::nullopt",
    "string_view": "std::string_view",
    "string": "std::string std::to_string std::getline",
    "vector": "std::vector",
    "span": "std::span",
    "array": "std::array",
}

INCLUDE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]', re.M)


def strip(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", " ", src, flags=re.S)
    src = re.sub(r"//[^\n]*", " ", src)
    src = re.sub(r'"(?:\\.|[^"\\\n])*"', '""', src)
    src = re.sub(r"'(?:\\.|[^'\\\n])+'", "''", src)
    return src


def includes_of(path: Path, seen: set) -> set:
    """Headers reachable from `path` through project (quoted) includes."""
    got = set()
    if path in seen or not path.exists():
        return got
    seen.add(path)
    for kind, name in INCLUDE.findall(path.read_text()):
        got.add(name)
        if kind == '"':
            got |= includes_of(path.parent / name, seen)
    return got


def used(code: str, ident: str) -> bool:
    if ident.startswith("std::"):
        return re.search(r"(?<![\w:])" + re.escape(ident) + r"\b", code) is not None
    # bare names: not a member/qualified access, and for POSIX calls require a
    # call or a `::name` use so e.g. a local called `close_all` never matches
    return re.search(r"(?<![\w.>])(?:::)?" + re.escape(ident) + r"\b(?!\s*[:=]{2})", code) is not None


DECL = re.compile(r"\b(?:bool|int|void|auto|size_t|ssize_t|unsigned|long|std::\w+|\w+\*?&?)\s+(?:\w+::)?(\w+)\s*\([^;{)]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:\{|;)")


def without_declarations(code: str) -> str:
    """Drop `bool read(T* out) {` style declarations so a METHOD named like a
    POSIX call is not mistaken for a use of it. A real call is never preceded
    by a type, except after `return`/`=`, which the pattern does not touch."""
    return DECL.sub(lambda m: " " if m.group(1) in {"read", "write", "open", "close", "poll", "bind",
                                                   "kill", "sleep", "access", "recv", "socket"} and
                    not m.group(0).lstrip().startswith("return") else m.group(0), code)


def main() -> int:
    bad = 0
    for cpp in sorted(SRC.glob("*.cpp")):
        have = includes_of(cpp, set())
        code = without_declarations(strip(cpp.read_text()))
        # identifiers declared locally in this file are not library uses
        for header, idents in NEEDS.items():
            if any(h in have for h in header.split("|")):
                continue
            missing = [i for i in idents.split() if used(code, i)]
            # `read`/`write`/`open`/`close`/`bind`/`poll`/`kill`/`sleep` collide with
            # method names; keep only ones used as free/`::` calls
            missing = [i for i in missing
                       if i.startswith("std::") or not i.islower() or
                       re.search(r"(?<![\w.>])(?:::)?" + re.escape(i) + r"\s*\(", code)]
            if missing:
                bad += 1
                print(f"{cpp.name}: needs <{header.split('|')[0]}> for {', '.join(missing)}")
    if bad == 0:
        print("include hygiene: OK")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
