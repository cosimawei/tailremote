#include "DeviceDirectory.h"
int main() {
    tv::Tailnet n;
    n.authority="hub.test.ts.net:7443";
    n.selfIps={"100.64.1.1"};
    tv::TailnetPeer p;
    p.dns="pc.test.ts.net"; p.id="id1"; p.ips={"100.64.1.2"}; p.latencyMs=20;
    p.lan.push_back({"","private-mac","private-ip","private-broadcast","private-subnet"});
    auto other=p;
    other.dns="shared.other.ts.net"; other.ips={"100.64.1.3"};
    n.peers={p,other};
    if (!tv::directoryAccess(n,n.selfIps[0]) || !tv::directoryAccess(n,p.ips[0]) ||
        tv::directoryAccess(n,other.ips[0]) || tv::directoryAccess(n,"")) return 1;
    n.peers[0].ips.push_back("fd7a:115c:a1e0::1234");
    if (!tv::sameViewer(n,p.ips[0],n.peers[0].ips[1]) || tv::sameViewer(n,p.ips[0],other.ips[0]) ||
        tv::sameViewer(n,"","")) return 5;
    auto stale=p; stale.id="old";
    auto s=tv::directoryJson(n,{p,other,stale},p.ips[0],false);
    if (s.find("private")!=s.npos || s.find("shared")!=s.npos) return 2;
    auto doc=tv::JsonDoc::parse(s);
    auto list=doc.root()["devices"];
    std::string here;
    list.forEachArray([&](tv::JsonVal item){if (item.boolean("here")) here=item.str("dns");});
    if (list.size()!=2 || here!=p.dns) return 3;
    if (tv::directoryTarget(n,p.dns,"old")) return 4;
    return 0;
}
