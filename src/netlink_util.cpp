#include "netlink_util.h"

#include <cerrno>
#include <cstring>
#include <string>
#include <unordered_map>

#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

namespace netlink_util {

namespace {

[[nodiscard]]
constexpr std::size_t nl_align(std::size_t n) noexcept
{
    return (n + 3U) & ~static_cast<std::size_t>(3U);
}

// ifindex -> name. if_indextoname() opens a socket + ioctl on every call;
// during a network change dozens of events arrive back to back, so names are
// remembered. NEWLINK/DELLINK carry IFLA_IFNAME and keep the map truthful.
std::unordered_map<unsigned, std::string>& name_cache()
{
    static std::unordered_map<unsigned, std::string> cache;
    return cache;
}

// Extract IFLA_IFNAME from the attributes following an ifinfomsg.
[[nodiscard]]
std::string link_name(const char* attrs, std::size_t attrs_len)
{
    std::size_t off = 0;
    while (off + sizeof(rtattr) <= attrs_len) {
        rtattr a{};
        std::memcpy(&a, attrs + off, sizeof(a));
        if (a.rta_len < sizeof(rtattr) || off + a.rta_len > attrs_len) break;
        if (a.rta_type == IFLA_IFNAME) {
            const char* v = attrs + off + RTA_LENGTH(0);
            const std::size_t vlen = a.rta_len - RTA_LENGTH(0);
            return std::string(v, ::strnlen(v, vlen));
        }
        off += nl_align(a.rta_len);
    }
    return {};
}

[[nodiscard]]
bool name_matters(const std::string& name, const std::function<bool(std::string_view)>& relevant)
{
    return relevant(name);
}

// Address events: resolve the name through the cache, falling back to one
// if_indextoname(). An interface we cannot resolve is treated as relevant.
[[nodiscard]]
bool iface_matters(unsigned index, const std::function<bool(std::string_view)>& relevant)
{
    auto& cache = name_cache();
    const auto it = cache.find(index);
    if (it != cache.end()) {
        return name_matters(it->second, relevant);
    }

    char name[IF_NAMESIZE] = {};
    if (::if_indextoname(index, name) == nullptr) {
        return true;
    }
    cache.emplace(index, name);
    return relevant(name);
}

} // namespace

int open_route_socket() noexcept
{
    const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
    if (fd < 0) {
        return -1;
    }
    sockaddr_nl sa{};
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool drain_route_events(int fd, const std::function<bool(std::string_view)>& relevant)
{
    bool matters = false;
    alignas(8) char buf[8192];

    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == ENOBUFS) { matters = true; name_cache().clear(); continue; }
            break;
        }
        if (n == 0) break;

        const auto len = static_cast<std::size_t>(n);
        std::size_t off = 0;
        while (off + sizeof(nlmsghdr) <= len) {
            nlmsghdr h{};
            std::memcpy(&h, buf + off, sizeof(h));
            if (h.nlmsg_len < sizeof(h) || off + h.nlmsg_len > len) break;

            const char* payload = buf + off + NLMSG_HDRLEN;
            const std::size_t plen = h.nlmsg_len - NLMSG_HDRLEN;

            switch (h.nlmsg_type) {
                case RTM_NEWLINK:
                case RTM_DELLINK:
                    if (plen >= sizeof(ifinfomsg)) {
                        ifinfomsg m{};
                        std::memcpy(&m, payload, sizeof(m));
                        if (m.ifi_index <= 0) break;
                        const auto index = static_cast<unsigned>(m.ifi_index);

                        const std::size_t hdr = nl_align(sizeof(ifinfomsg));
                        const std::string name =
                            plen > hdr ? link_name(payload + hdr, plen - hdr) : std::string{};

                        if (!name.empty()) {
                            // Authoritative name straight from the kernel
                            // (also for DELLINK, where the iface is gone and
                            // if_indextoname() could no longer resolve it).
                            if (h.nlmsg_type == RTM_DELLINK) {
                                name_cache().erase(index);
                            } else {
                                name_cache()[index] = name;
                            }
                            if (name_matters(name, relevant)) matters = true;
                        } else if (iface_matters(index, relevant)) {
                            matters = true;
                        }
                    }
                    break;
                case RTM_NEWADDR:
                case RTM_DELADDR:
                    if (plen >= sizeof(ifaddrmsg)) {
                        ifaddrmsg m{};
                        std::memcpy(&m, payload, sizeof(m));
                        const bool link_scope = m.ifa_family == AF_INET6 && m.ifa_scope == RT_SCOPE_LINK;
                        if (!link_scope && iface_matters(m.ifa_index, relevant)) {
                            matters = true;
                        }
                    }
                    break;
                default:
                    break;
            }
            off += nl_align(h.nlmsg_len);
        }
    }
    return matters;
}

} // namespace netlink_util
