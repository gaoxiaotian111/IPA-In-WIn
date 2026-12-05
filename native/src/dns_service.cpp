// Wire protocol: apple-oss-distributions/mDNSResponder, tag 2200.80.16,
// mDNSShared/{dnssd_ipc.h,dnssd_clientstub.c,uds_daemon.c}.
// Real records and TTLs come from the Windows DNS client (DnsQuery_W).
#include "dns_service.h"
#include "network_interfaces.h"
#include <winsock2.h>
#include <windows.h>
#include <windns.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <cstdio>
namespace ipa {
namespace {
uint32_t be32(const uint8_t* p) { return uint32_t(p[0])<<24 | uint32_t(p[1])<<16 | uint32_t(p[2])<<8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0])<<8 | p[1]; }
void put32(std::vector<uint8_t>& b,uint32_t n) { for (int s=24;s>=0;s-=8) b.push_back(uint8_t(n>>s)); }
void put16(std::vector<uint8_t>& b,uint16_t n) { b.push_back(uint8_t(n>>8)); b.push_back(uint8_t(n)); }
std::string utf8(const wchar_t* s) {
    int n=WideCharToMultiByte(CP_UTF8,0,s,-1,nullptr,0,nullptr,nullptr);
    if (!n) throw std::runtime_error("DNS name UTF-8 conversion");
    std::string out(n,'\0'); WideCharToMultiByte(CP_UTF8,0,s,-1,out.data(),n,nullptr,nullptr); out.pop_back(); return out;
}
std::wstring wide(const std::string& s) {
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,nullptr,0);
    if (!n) throw std::runtime_error("DNS name UTF-16 conversion");
    std::wstring out(n,L'\0'); MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,s.c_str(),-1,out.data(),n); return out;
}
std::vector<uint8_t> wire_name(std::string name) {
    std::vector<uint8_t> out;
    for(size_t at=0;at<name.size();) {
        auto end=name.find('.',at); if(end==std::string::npos) end=name.size();
        if(end==at || end-at>63) throw std::runtime_error("DNS label encoding");
        out.push_back(uint8_t(end-at)); out.insert(out.end(),name.begin()+at,name.begin()+end); at=end+1;
    }
    out.push_back(0); return out;
}
struct Record { std::string name; uint16_t type; uint32_t ttl; std::vector<uint8_t> data; int error=0; };
std::vector<Record> query(const std::string& name,uint16_t type,bool intermediates,bool trace) {
    PDNS_RECORDW records=nullptr;
    auto w=wide(name);
    const auto status=DnsQuery_W(w.c_str(),type,DNS_QUERY_STANDARD|DNS_QUERY_NO_MULTICAST,nullptr,
        reinterpret_cast<PDNS_RECORD*>(&records),nullptr);
    std::unique_ptr<DNS_RECORDW,void(*)(DNS_RECORDW*)> owner(records,[](DNS_RECORDW* p){if(p) DnsRecordListFree(p,DnsFreeRecordList);});
    if(trace) std::fprintf(stderr,"[dns] name=%s type=%u WindowsStatus=%lu\n",name.c_str(),type,(unsigned long)status);
    if(status) {
        int error;
        switch(status) {
        case DNS_ERROR_RCODE_NAME_ERROR: case DNS_INFO_NO_RECORDS: error=-65554; break;
        case ERROR_TIMEOUT: error=-65568; break;
        case DNS_ERROR_RCODE_REFUSED: error=-65553; break;
        case ERROR_INVALID_NAME: error=-65540; break;
        case DNS_ERROR_RCODE_SERVER_FAILURE: error=-65537; break;
        default: // no name server, an unreachable network, a malformed answer ...
            std::fprintf(stderr,"[dns] lookup failed: Windows status %lu\n",(unsigned long)status);
            error=-65537; break;
        }
        return {{name,type,0,{},error}};
    }
    std::vector<Record> result;
    for(auto p=records;p;p=p->pNext) {
        // DnsQuery's cache/hosts answers may use section 0 (observed for
        // localhost); section is not necessarily a wire packet section here.
        if(p->Flags.S.Section>DnsSectionAnswer || (p->wType!=type && !(intermediates && p->wType==DNS_TYPE_CNAME))) continue;
        Record record{utf8(p->pName),p->wType,p->dwTtl,{}};
        if(record.name.empty() || record.name.back()!='.') record.name+='.';
        if(p->wType==DNS_TYPE_A) {
            const auto* b=reinterpret_cast<const uint8_t*>(&p->Data.A.IpAddress); record.data.assign(b,b+4);
        } else if(p->wType==DNS_TYPE_AAAA) {
            const auto* b=reinterpret_cast<const uint8_t*>(&p->Data.AAAA.Ip6Address); record.data.assign(b,b+16);
        } else if(p->wType==DNS_TYPE_CNAME || p->wType==DNS_TYPE_PTR) record.data=wire_name(utf8(p->Data.PTR.pNameHost));
        else throw std::runtime_error("DNS response record type " + std::to_string(p->wType));
        result.push_back(std::move(record));
    }
    if(result.empty()) result.push_back({name,type,0,{},-65554});
    return result;
}
}
struct DnsService::Impl {
    using Context=std::array<uint8_t,8>;
    struct Connection : std::enable_shared_from_this<Connection> {
        std::shared_ptr<LocalStream> server;
        std::vector<uint8_t> input;
        LocalStream::Rights rights;
        std::deque<std::vector<uint8_t>> output;
        size_t sent=0;
        bool established=false;
        std::set<Context> active; // lookups whose answers are still wanted
    };
    struct Finished {
        std::shared_ptr<Connection> connection; Context context{};
        std::vector<std::vector<uint8_t>> replies; std::string failure;
    };
    struct Signal {
        std::mutex mutex; std::condition_variable cv; uint64_t generation=0; bool stopping=false;
        std::deque<Finished> finished;
        std::function<void()> changed;
        void wake() { { std::lock_guard lock(mutex); ++generation; } cv.notify_one(); changed(); }
    };
    std::shared_ptr<Signal> signal=std::make_shared<Signal>();
    std::function<void(const std::string&)> failure;
    ExtractSocket extract;
    std::vector<std::shared_ptr<Connection>> connections;
    std::thread worker;
    bool trace;
    Impl(std::function<void()> changed,std::function<void(const std::string&)> fail,ExtractSocket get,bool logging)
        : failure(std::move(fail)),extract(std::move(get)),trace(logging) {
        signal->changed=std::move(changed);
        worker=std::thread([this]{try { run(); } catch(const std::exception& e){failure(e.what());}});
    }
    ~Impl(){stop();}
    void stop() {
        { std::lock_guard lock(signal->mutex); signal->stopping=true; }
        signal->cv.notify_all(); if(worker.joinable()) worker.join();
    }
    void request(Connection& c) {
        auto& b=c.input;
        const uint32_t flags=be32(b.data()+8),op=be32(b.data()+12);
        if(flags&~3u) throw std::runtime_error("DNS IPC flags " + std::to_string(flags));
        if(op==63) {
            Context context; std::copy_n(b.begin()+16,8,context.begin()); c.active.erase(context);
            size_t index=0;
            std::erase_if(c.output,[&](const auto& reply){
                const bool in_flight=(index++==0 && c.sent!=0);
                return !in_flight && reply.size()>=28 && std::equal(reply.begin()+16,reply.begin()+24,b.begin()+16);
            });
            c.rights.clear(); return;
        }
        size_t at=28;
        std::shared_ptr<LocalStream> errors=c.server;
        if(c.established) {
            if(at==b.size() || b[at++] || c.rights.size()!=1) throw std::runtime_error("DNS shared error socket");
            errors=extract(c.rights.front());
            if(!errors) throw std::runtime_error("DNS invalid error socket");
        }
        if(op!=1 && op!=8 && op!=15) throw std::runtime_error("DNS request operation " + std::to_string(op));
        auto read32=[&] { if(b.size()-at<4) throw std::runtime_error("DNS truncated request"); auto n=be32(b.data()+at); at+=4; return n; };
        auto read16=[&] { if(b.size()-at<2) throw std::runtime_error("DNS truncated request"); auto n=be16(b.data()+at); at+=2; return n; };
        auto string=[&] { auto e=std::find(b.begin()+at,b.end(),0); if(e==b.end()) throw std::runtime_error("DNS unterminated name");
            std::string s(b.begin()+at,e); at=size_t(e-b.begin())+1; return s; };
        uint32_t query_flags=0,protocols=0,scope=0;
        uint16_t type=0; std::string name;
        bool aaaa_fallback=false;
        if(op!=1) {
            query_flags=read32(); scope=read32();
            if(scope) throw std::runtime_error("DNS scoped interface " + std::to_string(scope));
            // Ordinary unicast resolution, intermediates and family filtering.
            constexpr uint32_t allowed=0x1000|0x4000|0x8000|0x10000|0x80000|0x80000000;
            if(query_flags&~allowed) throw std::runtime_error("DNS query flags " + std::to_string(query_flags));
            if(op==15) protocols=read32();
            name=string();
            if(op==8) { type=read16(); if(read16()!=1) throw std::runtime_error("DNS non-IN class"); }
            if(op==8 && type!=1 && type!=28 && type!=5 && type!=12) throw std::runtime_error("DNS query type " + std::to_string(type));
            if(op==15 && (protocols&~3u)) throw std::runtime_error("DNS address protocols");
            if(flags&2) while(at<b.size()) {
                uint16_t tag=read16(),n=read16();
                if(n>b.size()-at) throw std::runtime_error("DNS truncated TLV");
                bool zero=std::all_of(b.begin()+at,b.begin()+at+n,[](uint8_t v){return !v;});
                // Defaults do not request a custom resolver/privacy policy.
                const auto value=n==4?be32(b.data()+at):UINT32_MAX;
                // dns_sd_private.h: FailoverPolicyAllow=1. This service uses
                // the system resolver, with no custom encrypted DNS service
                // to fail away from; both default and allow use that resolver.
                if(tag==4 && n==4 && value<=1) {}
                else if(tag==3 && n==4 && value<=1) aaaa_fallback=value==1;
                else if(!(zero && (tag==2 || tag==6 || tag==8)))
                    throw std::runtime_error("DNS request TLV " + std::to_string(tag) + " value " + std::to_string(value));
                at+=n;
            }
        }
        if(at!=b.size()) throw std::runtime_error("DNS trailing request data");
        std::vector<uint8_t> success(4); size_t sent=0;
        if(errors==c.server) c.output.push_back(success);
        else if(errors->send(success,{},sent) || sent!=4) throw std::runtime_error("DNS error reply transport");
        c.rights.clear(); errors.reset(); c.established=true;
        if(op==1) return;
        if(flags&1) return;
        std::vector<uint16_t> types=op==8?std::vector<uint16_t>{type}:std::vector<uint16_t>{};
        if(op==15) { if(!protocols || (protocols&1)) types.push_back(1); if(!protocols || (protocols&2)) types.push_back(28); }
        // Each record type is answered as soon as it is known, as mDNSResponder
        // does. A lookup can take many seconds, so it must not hold up others.
        Context context; std::copy_n(b.begin()+16,8,context.begin());
        c.active.insert(context);
        for(auto t:types) std::thread([=,signal=signal,connection=c.shared_from_this(),trace=trace]{
            Finished done{connection,context};
            try { done.replies=lookup(name,t,op,query_flags,aaaa_fallback,context,trace); }
            catch(const std::exception& e) { done.failure=e.what(); }
            std::lock_guard lock(signal->mutex);
            if(signal->stopping) return;
            signal->finished.push_back(std::move(done)); ++signal->generation; signal->cv.notify_one();
        }).detach();
    }
    static std::vector<std::vector<uint8_t>> lookup(const std::string& name,uint16_t t,uint32_t op,uint32_t query_flags,
                                                    bool aaaa_fallback,const Context& context,bool trace) {
        std::vector<Record> records;
        bool usable=true;
        if(query_flags&0x8000) {
            std::vector<uint8_t> any(t==28?28:16); any[0]=uint8_t(any.size()); any[1]=t==28?30:2;
            usable=network_route(any).has_value();
        }
        if(!usable) records.push_back({name,t,0,{},-65554});
        else {
            records=query(name,t,(query_flags&0x1000)!=0,trace);
            if(t==28 && aaaa_fallback && records.size()==1 && records[0].error==-65554)
                records=query(name,1,(query_flags&0x1000)!=0,trace);
        }
        std::vector<std::vector<uint8_t>> replies;
        for(size_t i=0;i<records.size();++i) {
            const auto& r=records[i]; std::vector<uint8_t> payload;
            put32(payload,2u | (i+1<records.size()?1u:0u)); put32(payload,0); put32(payload,uint32_t(r.error));
            payload.insert(payload.end(),r.name.begin(),r.name.end()); payload.push_back(0);
            put16(payload,r.type); put16(payload,1); put16(payload,uint16_t(r.data.size()));
            payload.insert(payload.end(),r.data.begin(),r.data.end()); put32(payload,r.ttl);
            std::vector<uint8_t> reply; put32(reply,1); put32(reply,uint32_t(payload.size())); put32(reply,0); put32(reply,op==8?68:72);
            reply.insert(reply.end(),context.begin(),context.end()); put32(reply,0); reply.insert(reply.end(),payload.begin(),payload.end());
            replies.push_back(std::move(reply));
        }
        return replies;
    }
    void run() {
        uint64_t seen=0;
        for(;;) {
            std::vector<std::shared_ptr<Connection>> live; std::deque<Finished> finished;
            { std::unique_lock lock(signal->mutex);
                signal->cv.wait(lock,[&]{return signal->stopping || seen!=signal->generation;});
                if(signal->stopping) return;
                seen=signal->generation; finished.swap(signal->finished);
                live=connections; // keep removed endpoints alive until outside the signal lock
                std::erase_if(connections,[](auto& c){return c->server->state().eof;});
            }
            for(auto& done:finished) {
                if(!done.failure.empty()) throw std::runtime_error(done.failure);
                if(done.connection->active.contains(done.context))
                    for(auto& reply:done.replies) done.connection->output.push_back(std::move(reply));
            }
            for(auto& p:live) {
                auto& c=*p;
                while(!c.server->state().eof) {
                    size_t need=28;
                    if(c.input.size()>=28) {
                        if(be32(c.input.data())!=1 || be32(c.input.data()+4)>70000) throw std::runtime_error("DNS IPC header");
                        need+=be32(c.input.data()+4);
                    }
                    if(c.input.size()==need && need>=28) {
                        request(c); c.input.clear(); continue;
                    }
                    std::vector<uint8_t> bytes(need-c.input.size()); LocalStream::Rights rights; size_t n=0;
                    int e=c.server->receive(bytes,rights,false,n);
                    if(e==35 || !n) break;
                    if(e) throw std::runtime_error("DNS request transport " + std::to_string(e));
                    c.input.insert(c.input.end(),bytes.begin(),bytes.begin()+n);
                    c.rights.insert(c.rights.end(),rights.begin(),rights.end());
                }
                while(!c.output.empty()) {
                    size_t n=0; int e=c.server->send(std::span(c.output.front()).subspan(c.sent),{},n);
                    if(e==35 || e==32) break;
                    if(e) throw std::runtime_error("DNS reply transport " + std::to_string(e));
                    c.sent+=n; if(c.sent<c.output.front().size()) break;
                    c.output.pop_front(); c.sent=0;
                }
            }
        }
    }
};
DnsService::DnsService(std::function<void()> changed,std::function<void(const std::string&)> failure,ExtractSocket get,bool trace)
    : impl_(std::make_unique<Impl>(std::move(changed),std::move(failure),std::move(get),trace)) {}
DnsService::~DnsService()=default;
void DnsService::stop(){impl_->stop();}
std::shared_ptr<LocalStream> DnsService::connect() {
    auto signal=impl_->signal;
    auto pair=LocalStream::pair([signal]{signal->wake();});
    auto c=std::make_shared<Impl::Connection>(); c->server=pair[1];
    { std::lock_guard lock(signal->mutex); impl_->connections.push_back(c); }
    signal->wake(); return pair[0];
}
}
