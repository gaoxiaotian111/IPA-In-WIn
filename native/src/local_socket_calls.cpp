// xnu-10002.81.5: uipc_syscalls.c socketpair/sendit/recvit,
// uipc_usrreq.c unp_internalize/unp_externalize, sys/socket.h user64_msghdr.
#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>
#include <chrono>
#include <cstring>
namespace ipa {
namespace {
struct Message {
    uint64_t name; uint32_t name_length, pad1;
    uint64_t vectors; int32_t vector_count; uint32_t pad2;
    uint64_t control; uint32_t control_length; int32_t flags;
};
static_assert(sizeof(Message) == 48);
struct Control { uint32_t size; int32_t level, type; };
}
bool KernelFiles::local_socket_call(Cpu& c, int64_t call, std::unique_lock<std::mutex>& lock) {
    auto fail = [&](int e) { c.set_x(0,e); c.set_pstate(c.pstate() | (1u<<29)); return true; };
    auto done = [&](uint64_t n=0) { c.set_x(0,n); c.set_pstate(c.pstate() & ~(1u<<29)); return true; };
    auto missing = [&](const std::string& s) { c.fault("AF_LOCAL " + s + " is not implemented",c.pc()-4,0); return true; };
    auto& mem = c.proc.mem;
    if (call == 135) {
        if (c.x(0)!=1 || (c.x(1)!=1 && c.x(1)!=2) || c.x(2)!=0) return missing("socketpair domain/type/protocol");
        ensure_network(c.proc); // event wakeup only; no host network connection
        const int type = int(c.x(1));
        auto ends = LocalStream::pair([this] { network_->wake(); }, type == 2);
        std::array<int32_t,2> fds{-1,-1};
        for (int i=0;i<2;++i) {
            auto file=std::make_shared<OpenFile>(); file->flags=2;
            file->socket=Socket{1,type,c.proc.audit_token[1],c.proc.audit_token[2]}; file->socket->local=ends[i];
            fds[i]=allocate_fd({file,0});
            if (fds[i]<0) { if (fds[0]>=0) descriptors_.erase(fds[0]); return fail(24); }
        }
        if (!mem.write(c.x(3),fds.data(),sizeof fds)) {
            for (auto fd:fds) descriptors_.erase(fd);
            return fail(14);
        }
        return done();
    }
    auto it=descriptors_.find(int(c.x(0)));
    if (it==descriptors_.end() || !it->second.file->socket || !it->second.file->socket->local) return false;
    auto file=it->second.file; auto& socket=*file->socket; auto stream=socket.local;
    if (call==98 || call==409) return fail(56);
    if (call==134) { int e=stream->shutdown(int32_t(c.x(1))); return e?fail(e):done(); }
    if (call==54 && c.x(1)==0x4004667f)
        return mem.store<int32_t>(c.x(2),int32_t(stream->state().queued_bytes))?done():fail(14);
    const uint8_t unnamed[16]={16,1}; // uipc_usrreq.c sun_noname
    if (call==31 || call==32) {
        auto n=mem.load<uint32_t>(c.x(2));
        if (!n || (*n && !mem.write(c.x(1),unnamed,std::min(*n,16u))) || !mem.store<uint32_t>(c.x(2),16)) return fail(14);
        return done();
    }
    if ((call==105 || call==118) && c.x(1)==0xffff && (c.x(2)==0x1001 || c.x(2)==0x1002)) {
        const bool send=c.x(2)==0x1001;
        if (call==105) {
            if(c.x(4)<4) return fail(22);
            auto n=mem.load<int32_t>(c.x(3)); if(!n) return fail(14); if(*n<1)return fail(22);
            stream->capacity(send,std::min(*n,8<<20)); return done();
        }
        auto n=mem.load<uint32_t>(c.x(4)); if(!n)return fail(14);
        int32_t value=int32_t(stream->capacity(send)); auto length=c.x(3)?std::min(*n,4u):0;
        if(length && !mem.write(c.x(3),&value,length))return fail(14);
        return mem.store<uint32_t>(c.x(4),length)?done():fail(14);
    }
    const bool sendmsg=call==28 || call==402, recvmsg=call==27 || call==401;
    const bool writev=call==121 || call==412, readv=call==120 || call==411;
    const bool sendto=call==133 || call==413, recvfrom=call==29 || call==403;
    const bool writing=sendmsg || writev || sendto || call==4 || call==397;
    const bool reading=recvmsg || readv || recvfrom || call==3 || call==396;
    if (!writing && !reading) return false;
    if (writing && (it->second.guard_flags&16)) return missing("guarded write");
    Message msg{}; std::vector<GuestIoVec> vectors;
    int flags=sendmsg || recvmsg ? int(c.x(2)) : sendto || recvfrom ? int(c.x(3)) : 0;
    // sys/socket.h MSG_NOSIGNAL, uipc_syscalls.c::sendit/sendto: suppress
    // SIGPIPE for this operation only; EPIPE and socket state are unchanged.
    constexpr int no_signal = 0x80000;
    if (flags & ~(writing?(0x80 | no_signal):0xc2)) return missing("message flags " + std::to_string(flags));
    if (sendmsg || recvmsg) {
        if (!mem.read(c.x(1),&msg,sizeof msg)) return fail(14);
        if (sendmsg && msg.name) return fail(56);
    } else if (writev || readv) { msg.vectors=c.x(1); msg.vector_count=int32_t(c.x(2)); }
    if (sendmsg || recvmsg || writev || readv) {
        if (msg.vector_count<0 || msg.vector_count>1024) return fail(22);
        vectors.resize(msg.vector_count);
        if (!vectors.empty() && !mem.read(msg.vectors,vectors.data(),vectors.size()*sizeof(GuestIoVec))) return fail(14);
    } else vectors.push_back({c.x(1),c.x(2)});
    if (sendto && c.x(4)) return fail(56);
    uint64_t total=0;
    for (auto v:vectors) {
        if (v.size>INT32_MAX-total) return fail(22);
        total+=v.size;
        if (v.size && !mem.check(v.address,v.size,writing?kProtRead:kProtWrite)) return fail(14);
    }
    LocalStream::Rights rights;
    if (sendmsg && msg.control_length) {
        if (msg.control_length>65536) return fail(22);
        std::vector<uint8_t> control(msg.control_length);
        if (!mem.read(msg.control,control.data(),control.size())) return fail(14);
        for (size_t at=0;at<control.size();) {
            Control hdr{};
            if (control.size()-at<sizeof hdr) return fail(22);
            std::memcpy(&hdr,control.data()+at,sizeof hdr);
            if (hdr.size<12 || hdr.size>control.size()-at || (hdr.size-12)%4) return fail(22);
            if (hdr.level!=0xffff || hdr.type!=1) return missing("ancillary type");
            for (size_t p=at+12;p<at+hdr.size;p+=4) {
                int fd; std::memcpy(&fd,control.data()+p,4); auto found=descriptors_.find(fd);
                if (found==descriptors_.end()) return fail(9);
                if (found->second.guard_flags&4) return missing("guarded descriptor transfer");
                auto passed=found->second.file;
                if (!passed->socket || !passed->socket->local) return missing("SCM_RIGHTS for this descriptor kind");
                if (stream->same_channel(*passed->socket->local)) return missing("SCM_RIGHTS cyclic socket reference");
                rights.push_back(passed);
            }
            at+=(hdr.size+3)&~size_t(3);
        }
        if (!total && socket.type == 1) return missing("control-only stream message");
    }
    std::vector<uint8_t> bytes(size_t(total),0);
    size_t offset=0;
    if (writing) for (auto v:vectors) {
        if (v.size && !mem.read(v.address,bytes.data()+offset,v.size)) return fail(14);
        offset+=v.size;
    }
    auto [seconds,micros]=socket.timeouts[writing?0:1];
    auto now=std::chrono::steady_clock::now(), until=std::chrono::steady_clock::time_point::max();
    if (seconds || micros) {
        auto max_seconds=std::chrono::duration_cast<std::chrono::seconds>(until-now).count()-1;
        until=now+std::chrono::seconds(std::min(seconds,max_seconds))+std::chrono::microseconds(micros);
    }
    const auto stop=file_wait_stop_.get_token();
    size_t transferred=0;
    bool truncated=false, record=false;
    for (;;) {
        size_t count=0; LocalStream::Rights received;
        auto buffer=std::span(bytes).subspan(transferred);
        int error=writing?stream->send(buffer,rights,count):stream->receive(buffer,received,flags&2,count,&truncated,&record);
        if (!error) {
            transferred+=count;
            if (reading) rights.insert(rights.end(),received.begin(),received.end());
            if (writing) rights.clear();
            if (socket.type == 2 || transferred==total || !count || (reading && (!(flags&0x40) || (flags&2) || !rights.empty()))) break;
        } else if (error!=35) {
            if (transferred) break;
            if (error==32 && !socket.no_sigpipe && !(flags & no_signal)) return broken_pipe(c,lock);
            return fail(error);
        }
        if ((file->flags&4) || (flags&0x80)) { if (transferred) break; return fail(35); }
        auto generation=readiness_generation_;
        bool woke=file_locks_changed_.wait_until(lock,stop,until,[&]{return generation!=readiness_generation_;});
        if (stop.stop_requested()) { if (transferred) break; return fail(4); }
        if (!woke) { if (transferred) break; return fail(35); }
    }
    if (reading) {
        size_t copied=0;
        for (auto v:vectors) {
            size_t n=std::min<size_t>(v.size,transferred-copied);
            if (n && !mem.write(v.address,bytes.data()+copied,n)) return fail(14);
            copied+=n;
        }
        if (recvmsg) {
            std::vector<int32_t> fds;
            size_t capacity=msg.control && msg.control_length>=12 ? (msg.control_length-12)/4 : 0;
            for (auto& right:rights) {
                if (fds.size()==capacity) break;
                int fd=allocate_fd({std::static_pointer_cast<OpenFile>(right),0});
                if (fd<0) { for(auto n:fds) descriptors_.erase(n); return fail(24); }
                fds.push_back(fd);
            }
            uint32_t control_size=fds.empty()?0:uint32_t(12+fds.size()*4);
            std::vector<uint8_t> control(control_size);
            if (control_size) { Control hdr{control_size,0xffff,1}; std::memcpy(control.data(),&hdr,12); std::memcpy(control.data()+12,fds.data(),fds.size()*4); }
            msg.control_length=control_size;
            const uint32_t copied_name = record && msg.name ? std::min(msg.name_length, 16u) : 0;
            msg.name_length = copied_name ? 16 : 0; // uipc_syscalls.c copyout_sa reports the full length
            msg.flags = (fds.size()<rights.size()?0x20:0) | (truncated?0x10:0);
            if (copied_name && !mem.write(msg.name, unnamed, copied_name)) {
                for (auto fd : fds) descriptors_.erase(fd);
                return fail(14);
            }
            if ((control_size && !mem.write(msg.control,control.data(),control_size)) || !mem.write(c.x(1),&msg,sizeof msg)) {
                for (auto fd:fds) descriptors_.erase(fd);
                return fail(14);
            }
        }
        if (recvfrom && c.x(4)) {
            auto capacity = mem.load<uint32_t>(c.x(5));
            if (!capacity) return fail(14);
            const uint32_t length = record ? std::min(*capacity, 16u) : 0;
            if ((length && !mem.write(c.x(4), unnamed, length)) || !mem.store<uint32_t>(c.x(5),length ? 16u : 0u)) return fail(14);
        }
    }
    return done(transferred);
}
}
