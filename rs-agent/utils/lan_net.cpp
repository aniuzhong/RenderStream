#include "lan_net.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <Windows.h>

#include "encoding.h"

#pragma comment(lib, "iphlpapi.lib")

namespace rs::utils {
namespace {

std::vector<unsigned char> GetAdapterAddresses(ULONG flags, ULONG& rc) {
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf(size);
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
    rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
    }
    return buf;
}

std::string WideToUtf8(const wchar_t* value) {
    return value ? wstring_to_utf8(value) : std::string{};
}

bool IsVirtualAdapter(std::string_view friendly, std::string_view desc) {
    std::string combined;
    combined.reserve(friendly.size() + desc.size() + 1);
    combined.append(friendly).append("|").append(desc);
    std::ranges::transform(combined, combined.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    constexpr std::array<std::string_view, 17> keywords = {
        "wsl", "docker", "vmware", "virtual", "vethernet",
        "hyper-v", "tap", "tun", "vpn", "virtualbox",
        "zerotier", "tailscale", "wireguard", "openvpn",
        "bluestacks", "pseudo", "loopback"
    };
    return std::ranges::any_of(keywords, [&](std::string_view kw) {
        return combined.find(kw) != std::string::npos;
    });
}

bool IsVirtualAdapter(const IP_ADAPTER_ADDRESSES* adapter) {
    return IsVirtualAdapter(WideToUtf8(adapter->FriendlyName),
                            WideToUtf8(adapter->Description));
}

bool IsValidLanIp(uint32_t ip) {
    const uint32_t a = (ip >> 24) & 0xFF;
    const uint32_t b = (ip >> 16) & 0xFF;
    if (a == 127 || a == 0) return false;                           // loopback / zero
    if (a == 169 && b == 254) return false;                         // APIPA
    if (a >= 224) return false;                                     // multicast
    return true;
}

std::string FormatIpv4(uint32_t ip) {
    in_addr addr{};
    addr.s_addr = htonl(ip);
    char buf[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &addr, buf, sizeof(buf)))
        return {};
    return buf;
}

}  // namespace

std::string GetPrimaryLanIp() {
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = NO_ERROR;
    auto buf = GetAdapterAddresses(flags, rc);
    if (rc != NO_ERROR)
        return {};
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());

    std::optional<uint32_t> best_ip;
    int best_score = -10000;
    for (auto* a = addrs; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp)
            continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL)
            continue;

        const int score = IsVirtualAdapter(a) ? -1000 : 0;

        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            auto* sa = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            const uint32_t ip = ntohl(sa->sin_addr.s_addr);
            if (!IsValidLanIp(ip))
                continue;
            if (!best_ip || score > best_score) {
                best_score = score;
                best_ip = ip;
            }
        }
    }
    return best_ip ? FormatIpv4(*best_ip) : std::string{};
}

std::vector<std::string> BuildDirectedBroadcasts() {
    constexpr ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = NO_ERROR;
    auto buf = GetAdapterAddresses(flags, rc);
    if (rc != NO_ERROR)
        return {};
    auto* addrs = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data());

    std::vector<std::string> out;
    std::vector<uint32_t> seen;
    for (auto* a = addrs; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp)
            continue;
        if (a->IfType == IF_TYPE_SOFTWARE_LOOPBACK || a->IfType == IF_TYPE_TUNNEL)
            continue;
        if (IsVirtualAdapter(a))
            continue;

        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            auto* sa = reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr);
            const uint32_t ip = ntohl(sa->sin_addr.s_addr);
            const ULONG prefix = u->OnLinkPrefixLength;
            if (prefix > 32 || prefix == 0)
                continue;

            const uint32_t mask = 0xFFFFFFFFu << (32 - prefix);
            const uint32_t bcast = (ip & mask) | ~mask;
            if (std::ranges::contains(seen, bcast))
                continue;
            seen.push_back(bcast);
            if (auto text = FormatIpv4(bcast); !text.empty())
                out.push_back(std::move(text));
        }
    }
    return out;
}

} // namespace rs::utils
