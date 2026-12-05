// Kernel vnodes and descriptor table for the route B guest filesystem.
#pragma once
#include <array>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <set>
#include <span>
#include <stop_token>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include "code_signature.h"
#include "kqueue.h"
#include "necp_client.h"
#include "host_network.h"
#include "local_stream.h"
#include "dns_service.h"
#include "data_file.h"
namespace ipa {
// Darwin user64_iovec in bsd/sys/uio_internal.h.
struct GuestIoVec { uint64_t address, size; };
class Cpu;
class FilePage;
struct Port;
struct Process;
class KernelFiles {
public:
    KernelFiles();
    ~KernelFiles();
    bool open_data_volume(Process&, const std::filesystem::path&, std::string& home, std::string& error);
    bool save_data_volume();
    // Retain the vnode behind a readable fd. The reader keeps working after
    // close/unlink and performs bounded positional reads under the VFS lock.
    std::function<bool(uint64_t, std::span<uint8_t>)> file_reader(int fd, uint64_t& size);
    bool handle(Cpu&, int64_t syscall);
    std::string bundle_root, executable_path;
    std::string working_directory(); // chdir; launchd starts a process in /
    struct ExtensionFile {
        std::string path;
        uint32_t device;
        uint64_t inode;
        bool exists;
    };
    int canonical_extension_path(Cpu&, const std::string& path, ExtensionFile&);
    // proc_info.h vnode_info_path of a file. False: no such file.
    static constexpr size_t kPathInfo = 1176;
    bool path_information(Process&, const std::string& path, uint8_t* out);
    void add_file(std::string path, std::vector<uint8_t> bytes, const VerifiedCode* signature = nullptr,
                  uint64_t slice_offset = 0);
    bool add_system_symlink(const std::string& path, std::string target);
    bool set_system_file_mode(const std::string& path, uint32_t mode, uint32_t owner, uint32_t group);
    std::optional<std::vector<uint8_t>> read_system_executable(Process&, const std::string& path, std::string& resolved);
    void record_system_signature(const std::string& resolved, const VerifiedCode&, uint64_t slice_offset);
    std::shared_ptr<Kqueue> get_kqueue(int fd);
    int get_necp_read_source(uint64_t fd, std::shared_ptr<NecpReadSource>& source);
    int get_pipe_token(uint64_t fd, std::shared_ptr<uint8_t>& token);
    struct PipeEvent { int64_t bytes; bool eof, ready; uint64_t sequence; };
    std::optional<PipeEvent> pipe_event(uint64_t fd, const std::shared_ptr<uint8_t>& token,
                                        bool writing, int64_t watermark);
    int watch_vnode(uint64_t fd, uint32_t mask, std::shared_ptr<VnodeWatch>& watch);
    int descriptor_capacity();
    int descriptor_limit();
    void stop_lock_waits() { file_wait_stop_.request_stop(); }
    void stop_network();
    int get_socket_token(uint64_t fd, std::shared_ptr<uint8_t>& token);
    struct SocketEvent { int64_t bytes; bool eof, ready; uint64_t sequence; int error; };
    std::optional<HostSocket::State> socket_state(uint64_t fd, const std::shared_ptr<uint8_t>& token);
    std::optional<SocketEvent> socket_event(uint64_t fd, const std::shared_ptr<uint8_t>& token,
                                          bool writing, int64_t watermark);
    static constexpr int max_files_per_process = 1024;
    int open_semaphore(const std::shared_ptr<Port>& port, uint32_t access);
    std::shared_ptr<Port> semaphore_fd(int fd, bool close);
private:
    struct OpenFile;
    struct Node;
    struct VolumeStore;
    std::unique_ptr<VolumeStore> volume_;
    std::filesystem::path volume_directory_;
    void dirty_path(const std::string&);
    bool flush_volume(Node* only = nullptr, bool durable = true);
    void remove_unused(bool has_backup);
    struct FileLock {
        uint64_t begin, end; // half-open; UINT64_MAX for an open-ended range
        const void* owner; // the open description (OFD locks, flock), or the process (POSIX locks)
        int32_t pid;
        int16_t type;
    };
    struct Node {
        std::string path;
        std::string payload;
        std::shared_ptr<DataFile> storage;
        std::vector<uint8_t> bytes;
        std::map<uint64_t, std::shared_ptr<FilePage>> shared_pages;
        const uint8_t* mapped_bytes = nullptr;
        uint64_t mapped_size = 0;
        uint64_t inode = 0, created_ns = 0, changed_ns = 0;
        std::optional<std::array<int64_t, 2>> birth_time; // explicit ATTR_CMN_CRTIME (user64_timespec)
        std::optional<std::array<int64_t, 2>> access_time, modification_time;
        uint32_t device = 1;
        bool directory = false;
        uint8_t random_device = 0; // devfs random=1, urandom=2
        // Root volume (rootfs.tar) metadata; mode 0 = this mount's defaults (0444/0555, 501:501).
        bool symlink = false;
        std::string link;
        uint32_t mode = 0, uid = 501, gid = 501;
        int64_t mtime = 0;
        bool from_root = false;
        bool from_system_image = false; // supplemental regular file with verified APFS permissions
        bool data_volume = false; // writable data volume (/private/var); mode/uid/gid are real
        std::vector<FileLock> locks;
        std::map<std::string, std::vector<uint8_t>> xattrs;
        std::vector<std::weak_ptr<VnodeWatch>> watchers;
        std::map<uint64_t, VerifiedCode> signatures; // immutable vnode, keyed by slice base
        const uint8_t* data() const { return mapped_bytes ? mapped_bytes : bytes.data(); }
        void read_bytes(uint64_t offset, uint8_t* out, uint64_t length) const;
        void write_bytes(uint64_t offset, const uint8_t* in, uint64_t length);
        bool resize_bytes(uint64_t length);
        uint64_t size() const { return storage ? storage->size() : mapped_bytes ? mapped_size : bytes.size(); }
        uint32_t posix_mode() const;
        uint64_t data_length() const { return symlink ? link.size() : size(); }
        std::array<int64_t, 2> stat_time(bool change = false) const;
        void mark_modified();
    };
    void prepare_file(Node&);
    struct Socket {
        int domain, type;
        uint32_t uid, gid; // so_cred at socket creation
        uint64_t local_inode = 0;
        std::shared_ptr<HostSocket> host;
        std::shared_ptr<LocalStream> local;
        std::shared_ptr<NecpSocketFlow> necp; // SO_NECP_CLIENTUUID
        bool bound = false;                   // by the app, not by connect
        uint32_t control_unit = 0;
        uint64_t control_sequence = 0;
        std::deque<std::vector<uint8_t>> control_replies;
        uint32_t options = 0;
        bool defunct_ok = domain != 1; // uipc_socket.c::socreate_internal marks PF_LOCAL SOF_NODEFUNCT
        bool no_delay = false, no_sigpipe = false, dont_fragment = false;
        // uipc_usrreq.c::unp_attach uses different limits for local datagrams.
        std::array<int32_t, 2> buffer_bytes{domain != 1 ? 131072 : type == 2 ? 2048 : 8192,
                                            domain != 1 ? 131072 : type == 2 ? 4096 : 8192};
        std::array<std::array<int64_t, 2>, 2> timeouts{};    // send, receive: user64_timeval
        std::array<int32_t, 2> linger{};                     // struct linger
        std::map<std::pair<int, int>, int32_t> other_options; // keepalive timing and IPv6, kept for getsockopt
        uint8_t tos = 0, ttl = 64; // tcp_subr.c::tcp_newtcpcb, netinet/ip.h IPDEFTTL
    };
    struct DirectoryEntry { std::string name; uint64_t inode; bool directory; bool symlink = false; };
    struct Pipe {
        // xnu-10002.81.5 sys_pipe.c::choose_pipespace and bsd/sys/pipe.h.
        static constexpr size_t capacity = 16384, max_capacity = 65536, atomic_write = 512;
        std::vector<uint8_t> bytes = std::vector<uint8_t>(capacity);
        static std::array<int64_t, 2> now();
        std::array<int64_t, 2> created = now(), read_time = created, write_time = created;
        size_t head = 0, used = 0;
        bool reader_open = true, writer_open = true;
        uint64_t sequence = 0;
        std::condition_variable_any changed;
    };
    // R_OK 4, W_OK 2, X_OK 1 for the mobile user, as vnode_authorize grants them.
    static uint32_t user_access(const Node&);
    std::vector<uint8_t> vnode_attributes(const Node&, const uint32_t* attrs, uint64_t options,
                                          uint64_t capacity) const;
    struct OpenFile {
        std::shared_ptr<Node> node;
        uint64_t offset = 0;
        uint32_t flags = 0;
        std::shared_ptr<Kqueue> queue;
        std::vector<DirectoryEntry> entries;
        std::shared_ptr<Port> semaphore;
        std::shared_ptr<NecpDescriptor> necp;
        bool confined = false, no_sigpipe = false;
        std::optional<Socket> socket;
        std::shared_ptr<Pipe> pipe;
        int output_stream = 0; // host capture destination, survives guest dup and redirection
        uint64_t pipe_inode = 0;
    };
    struct Descriptor {
        std::shared_ptr<OpenFile> file;
        uint32_t fd_flags = 0;
        std::shared_ptr<NecpReadSource> read_source;
        uint64_t guard = 0;
        uint32_t guard_flags = 0;
        std::shared_ptr<uint8_t> vnode_token;
        std::shared_ptr<uint8_t> pipe_token;
        std::shared_ptr<uint8_t> socket_token;
    };
    int record_lock(Cpu&, OpenFile&, int command, std::unique_lock<std::mutex>&);
    int whole_file_lock(Cpu&, OpenFile&, uint32_t operation, std::unique_lock<std::mutex>&);
    bool broken_pipe(Cpu&, std::unique_lock<std::mutex>&);
    int pipe_io(Cpu&, OpenFile&, bool writing, uint64_t address, size_t length,
                  size_t& transferred, std::unique_lock<std::mutex>&, std::span<const GuestIoVec> vectors = {});
    void release_file_locks(OpenFile&, const void* owner);
    int ready_events(int fd) const;
    int wait_ready(const std::function<int()>& scan, int64_t timeout_ns, std::unique_lock<std::mutex>&, int& error);
    bool poll_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    bool network_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&,
                      std::optional<uint32_t> accept_capacity);
    bool local_socket_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    bool control_socket_call(Cpu&, int64_t syscall, std::unique_lock<std::mutex>&);
    uint32_t next_control_unit_ = 0;
    void ensure_network(Process&);
    std::unique_ptr<HostNetwork> network_;
    std::unique_ptr<DnsService> dns_;
    uint64_t readiness_generation_ = 0;
    std::condition_variable_any file_locks_changed_;
    std::stop_source file_wait_stop_;
    std::string directory_ = "/";
    uint32_t creation_mask_ = 022;
    bool extended_call(Cpu&, int64_t syscall);
    int next_fd(int minimum = 0) const; // caller holds mutex_
    static void prepare_descriptor(Descriptor&);
    int allocate_fd(Descriptor descriptor, int minimum = 0);
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<Node>> nodes_;
    std::set<std::string> namespace_paths_; // the keys of nodes_ that do not come from the root volume
    bool has_system_symlinks_ = false;
    // The directory resolve() walked to last, until something changes the names.
    struct { std::string path, target; int links = 0; } resolved_parent_;
    std::vector<std::weak_ptr<Node>> mapped_files_;
    std::map<int, Descriptor> descriptors_;
    int descriptor_capacity_ = 25; // xnu bsd/sys/filedesc.h NDFILE at exec
    std::array<uint64_t, 2> nofile_limits_{256, INT64_MAX}; // soft and hard at exec
    std::map<std::string, uint64_t> inode_numbers_;
    uint64_t next_inode_ = 1;
    uint64_t inode_for(const std::string&);
    void list_directory(Process&, OpenFile&);
    std::shared_ptr<Node> lookup(Process&, const std::string& path);
    // xnu namei-style resolution through root-volume symlinks. Returns the
    // canonical path, or errno via `error` (ENOENT, ENOTDIR, ELOOP).
    std::optional<std::string> resolve(Process&, const std::string& path, bool follow_last, bool deny_links, int& error);
    bool virtual_owns(Process&, const std::string& path);
    int map_with_linking(Cpu&, std::string& stop);
};
}
