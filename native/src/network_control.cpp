#include "kernel_files.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>
namespace ipa {
namespace {
template<class T> T read(const uint8_t* p) { T n; std::memcpy(&n,p,sizeof n); return n; }
template<class T> void put(std::vector<uint8_t>& b,size_t at,T n) { std::memcpy(b.data()+at,&n,sizeof n); }
// Virtual kernel's default RFC 6724 policy table, exactly the defaults in
// xnu-10002.81.5 bsd/netinet6/in6_src.c::addrsel_policy_init. Not host identity.
std::pair<uint16_t,uint16_t> policy(std::span<const uint8_t> sa) {
    if(sa.size()<2) return {0,0};
    if(sa[1]==2) return {4,35};
    if(sa[1]!=30 || sa.size()<28) return {0,0};
    auto p=sa.subspan(8,16);
    auto zero=[&](size_t n){return std::all_of(p.begin(),p.begin()+n,[](uint8_t b){return !b;});};
    if(zero(15) && p[15]==1) return {0,50};
    if(zero(10) && p[10]==255 && p[11]==255) return {4,35};
    if(zero(12)) return {3,1};
    if(p[0]==0x20 && p[1]==2) return {2,30};
    if(p[0]==0x20 && p[1]==1 && p[2]==0 && p[3]==0) return {5,5};
    if((p[0]&0xfe)==0xfc) return {13,3};
    if(p[0]==0xfe && (p[1]&0xc0)==0xc0) return {11,1};
    if(p[0]==0x3f && p[1]==0xfe) return {12,1};
    return {1,40};
}
int netsrc(std::span<const uint8_t> request,std::vector<uint8_t>& reply) {
    // bsd/net/netsrc.h: req=36, repv1=40, repv2=56; native-endian fields.
    if(request.size()<36) return 22;
    uint32_t version=read<uint32_t>(request.data()),scope=read<uint32_t>(request.data()+4);
    if(version!=1 && version!=2) return 22;
    auto destination=request.subspan(8,28);
    if((destination[1]!=2 && destination[1]!=30) || destination[0]<(destination[1]==2?16:28)) return 22;
    size_t start=destination[1]==2?4:8,end=destination[1]==2?8:24;
    if(std::all_of(destination.begin()+start,destination.begin()+end,[](uint8_t b){return !b;})) return 22;
    auto route=network_route(destination,scope);
    if(version==1 && !route) return 65;
    reply.assign(version==1?40:56,0);
    uint32_t flags=0;
    if(route) {
        std::copy(route->source.begin(),route->source.end(),reply.begin());
        flags=0x20 | (route->direct?0x40:0);
        if(version==2) put<uint16_t>(reply,52,uint16_t(route->index));
    } else if(destination[1]==30) { reply[0]=28; reply[1]=30; }
    // No nstat route collector is installed in this virtual kernel, so its
    // optional RTT/connection counters remain zero, as netsrc_common specifies.
    const size_t p=version==1?30:44;
    if(version==1) put<uint16_t>(reply,28,uint16_t(flags&0x1f)); else put<uint32_t>(reply,40,flags);
    auto [src_label,src_precedence]=policy(std::span(reply).first(28));
    auto [dst_label,dst_precedence]=policy(destination);
    put<uint16_t>(reply,p,src_label); put<uint16_t>(reply,p+2,src_precedence);
    put<uint16_t>(reply,p+4,dst_label); put<uint16_t>(reply,p+6,dst_precedence);
    return 0;
}
}
bool KernelFiles::control_socket_call(Cpu& c,int64_t call,std::unique_lock<std::mutex>& lock) {
    auto fail=[&](int e){c.set_x(0,e);c.set_pstate(c.pstate()|(1u<<29));return true;};
    auto done=[&](uint64_t n=0){c.set_x(0,n);c.set_pstate(c.pstate()&~(1u<<29));return true;};
    auto missing=[&](const std::string& s){c.fault("kernel control "+s+" is not implemented",c.pc()-4,0);return true;};
    auto& mem=c.proc.mem;
    // kern_control.c: PF_SYSTEM/SYSPROTO_CONTROL datagram endpoint.
    if(call==97 && c.proc.opts.network && c.x(0)==32) {
        if(c.x(1)!=2 || c.x(2)!=2) return missing("socket type/protocol");
        ensure_network(c.proc);
        auto file=std::make_shared<OpenFile>();file->flags=2;
        file->socket=Socket{32,2,c.proc.audit_token[1],c.proc.audit_token[2]};
        const int fd=allocate_fd({file,0}); return fd<0?fail(24):done(fd);
    }
    auto it=descriptors_.find(int(c.x(0)));
    if(it==descriptors_.end() || !it->second.file->socket || it->second.file->socket->domain!=32) return false;
    auto file=it->second.file;auto& socket=*file->socket;
    if(call==54 && c.x(1)==0xc0644e03) { // kern_control.h CTLIOCGINFO, ctl_info=100
        std::array<uint8_t,100> info{};
        if(!mem.read(c.x(2),info.data(),info.size())) return fail(14);
        const auto end=std::find(info.begin()+4,info.end(),0);
        if(end==info.end()) return fail(22);
        std::string name(info.begin()+4,end);
        if(name!="com.apple.netsrc") return missing("service "+name);
        uint32_t id=1;std::memcpy(info.data(),&id,4); // first registered virtual controller
        return mem.write(c.x(2),info.data(),info.size())?done():fail(14);
    }
    if(call==98 || call==409) {
        if(socket.control_unit) return fail(56);
        std::array<uint8_t,32> address{};
        if(c.x(2)!=32) return fail(22);
        if(!mem.read(c.x(1),address.data(),32)) return fail(14);
        if(address[1]!=32 || read<uint16_t>(address.data()+2)!=2) return fail(47);
        if(read<uint32_t>(address.data()+4)!=1) return fail(2);
        if(read<uint32_t>(address.data()+8)) return missing("explicit unit assignment");
        socket.control_unit=++next_control_unit_;
        return done();
    }
    if(call==54 && c.x(1)==0x4004667f)
        return mem.store<uint32_t>(c.x(2),socket.control_replies.empty()?0:uint32_t(socket.control_replies.front().size()))?done():fail(14);
    const bool send=call==133 || call==413 || call==4 || call==397;
    const bool receive=call==29 || call==403 || call==3 || call==396;
    if(!send && !receive) return false;
    if(!socket.control_unit) return fail(57);
    if(c.x(2)>INT32_MAX) return fail(22);
    const bool addressed=call==133 || call==413 || call==29 || call==403;
    int flags=addressed?int(c.x(3)):0;
    if(flags&~(send?0x80:0x82)) return missing("send/receive flags");
    if(addressed && c.x(4)) return missing("send/receive address");
    if(send) {
        std::vector<uint8_t> request(size_t(c.x(2)),0),reply;
        if(!mem.read(c.x(1),request.data(),request.size())) return fail(14);
        int e=netsrc(request,reply);if(e)return fail(e);
        if(socket.control_replies.size()>=1024) return fail(55);
        socket.control_replies.push_back(std::move(reply));++socket.control_sequence;
        network_->wake();return done(request.size());
    }
    while(socket.control_replies.empty()) {
        if((file->flags&4) || (flags&0x80)) return fail(35);
        const auto generation=readiness_generation_;
        file_locks_changed_.wait(lock,file_wait_stop_.get_token(),[&]{return generation!=readiness_generation_;});
        if(file_wait_stop_.stop_requested()) return fail(4);
    }
    const auto& reply=socket.control_replies.front();const size_t n=std::min<size_t>(c.x(2),reply.size());
    if(n && !mem.write(c.x(1),reply.data(),n)) return fail(14);
    if(!(flags&2)) socket.control_replies.pop_front();
    return done(n);
}
}
