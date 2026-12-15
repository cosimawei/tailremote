#pragma once
#include "Tailnet.h"
#include <algorithm>
#include <chrono>
#include <mutex>

namespace tv {
// 仅使用同一 tailnet 当前仍可见的节点，排除其他网络共享的设备和过期唤醒缓存。
inline bool memberDns(std::string_view dns, std::string_view authority) {
    const auto host = authority.substr(0, authority.find(':'));
    const auto dot = dns.find('.');
    const auto base = host.find('.');
    return dot != dns.npos && dot > 0 && base != host.npos && dns.substr(dot) == host.substr(base) &&
        dns.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ-.") == dns.npos;
}

// 同一台 Tailscale 设备的浏览器与 .NET 客户端可能分别选择 IPv6 和 IPv4。
inline bool sameViewer(const Tailnet& net,const std::string& a,const std::string& b) {
    if (a.empty() || b.empty()) return false;
    if (a==b) return true;
    for (const auto& p:net.peers) {
        if (!p.id.empty() && std::find(p.ips.begin(),p.ips.end(),a)!=p.ips.end() &&
            std::find(p.ips.begin(),p.ips.end(),b)!=p.ips.end()) return true;
    }
    return false;
}

inline bool directoryAccess(const Tailnet& net, const std::string& ip) {
    if (ip.empty() || net.authority.empty()) return false;
    if (std::find(net.selfIps.begin(),net.selfIps.end(),ip) != net.selfIps.end()) return true;
    return std::any_of(net.peers.begin(),net.peers.end(),[&](const auto& p) {
        return memberDns(p.dns,net.authority) && std::find(p.ips.begin(),p.ips.end(),ip)!=p.ips.end();
    });
}

inline bool directoryTarget(const Tailnet& net, const std::string& dns, const std::string& id) {
    return memberDns(dns,net.authority) && std::any_of(net.peers.begin(),net.peers.end(),[&](const auto& p) {
        return p.dns==dns && (p.id.empty()?dns:p.id)==id;
    });
}

inline std::string directoryJson(const Tailnet& net, const std::vector<TailnetPeer>& found,
                                 const std::string& ip, bool local) {
    auto doc=MutJsonDoc::object();
    auto root=doc.root();
    auto host=net.authority.substr(0,net.authority.find(':'));
    root.set("host",host);
    auto rows=root.addArr("devices");
    if (!host.empty()) {
        const bool here=local || std::find(net.selfIps.begin(),net.selfIps.end(),ip)!=net.selfIps.end();
        rows.pushObj().set("dns",host).set("here",here).set("online",true);
    }
    for (const auto& p:found) {
        if (!directoryTarget(net,p.dns,p.id)) continue;
        auto node=std::find_if(net.peers.begin(),net.peers.end(),[&](const auto& n){return n.dns==p.dns;});
        const bool here=!local && std::find(node->ips.begin(),node->ips.end(),ip)!=node->ips.end();
        auto row=rows.pushObj();
        row.set("dns",p.dns).set("here",here).set("online",p.available)
           .set("wake",!p.available && !p.lan.empty()).set("lastSeen",p.lastSeen);
        if (p.latencyMs) row.set("ms",*p.latencyMs);
        if (!p.networkPath.empty()) row.set("path",p.networkPath.starts_with("relay")?"relay":"direct");
    }
    return doc.dump();
}

struct DirectoryCache {
    std::mutex mutex;
    std::string authority;
    std::chrono::steady_clock::time_point expires{};
    std::vector<TailnetPeer> found;
};
}
