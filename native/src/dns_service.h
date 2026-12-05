#pragma once
#include "local_stream.h"
#include <string>
namespace ipa {
// Host implementation of the mDNSResponder dnssd_ipc service, not a hook in
// libsystem_info/libsystem_dnssd. One request worker per guest process.
class DnsService {
public:
    using ExtractSocket = std::function<std::shared_ptr<LocalStream>(const std::shared_ptr<void>&)>;
    DnsService(std::function<void()> changed, std::function<void(const std::string&)> failure, ExtractSocket, bool trace = false);
    ~DnsService();
    void stop();
    std::shared_ptr<LocalStream> connect();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
