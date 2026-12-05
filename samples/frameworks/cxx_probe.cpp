#include <typeinfo>
#include <stdexcept>
#include <cstring>
#include <cstdint>
#include <memory>
#include <iostream>
#include <future>

struct CxxProbeBase { virtual ~CxxProbeBase() {} };
struct CxxProbeChild : CxxProbeBase {};
struct CxxProbePrivate : private CxxProbeBase {};

extern "C" const char *CxxLengthName() { return typeid(std::length_error).name(); }
extern "C" const char *CxxRangeName() { return typeid(std::out_of_range).name(); }
extern "C" long long CxxTypeEquality(long long selection) {
    const auto &value = selection ? typeid(std::out_of_range) : typeid(std::length_error);
    return value == typeid(std::length_error);
}
extern "C" unsigned long long CxxTypeHash(long long selection) {
    return (selection ? typeid(std::out_of_range) : typeid(std::length_error)).hash_code();
}

// Itanium single-inheritance descriptor: vptr, name, public base descriptor.
struct RttiLayout { const void *vptr; const char *name; const std::type_info *base; };
extern "C" long long CxxBaseLayout() {
    const auto *range = reinterpret_cast<const RttiLayout *>(&typeid(std::out_of_range));
    const auto *logic = reinterpret_cast<const RttiLayout *>(range->base);
    return range->base == &typeid(std::logic_error) && logic->base == &typeid(std::exception);
}
__attribute__((noinline))
extern "C" long long CxxReadDynamic(const CxxProbeBase *base) {
    return typeid(*base) == typeid(CxxProbeChild);
}
extern "C" long long CxxDynamicType() {
    CxxProbeChild child;
    CxxProbeBase *base = &child;
    return CxxReadDynamic(base);
}
extern "C" long long CxxCanCatch(long long mode) {
    const std::type_info *wanted = mode == 0 ? &typeid(std::exception) : &typeid(std::length_error);
    const std::type_info *thrown = &typeid(std::out_of_range);
    using Catch = bool (*)(const std::type_info *, const std::type_info *, void *&);
    auto vtable = *reinterpret_cast<const std::uintptr_t *const *>(wanted);
    auto fn = reinterpret_cast<Catch>(vtable[4]);
    void *object = reinterpret_cast<void *>(0x12340);
    bool matched = fn(wanted, thrown, object);
    return matched && object == reinterpret_cast<void *>(0x12340);
}
extern "C" void CxxThrowUnsupported() { throw 7; }
extern "C" void CxxWriteReadOnlyTypeInfo() {
    auto *info = const_cast<std::type_info *>(&typeid(std::length_error));
    *reinterpret_cast<volatile std::uintptr_t *>(info) = 0;
}

struct RttiBase { const std::type_info *type; long offsetFlags; };
struct RttiMultiple { const void *vptr; const char *name; unsigned flags; unsigned count; RttiBase bases[2]; };
extern "C" long long CxxPrivateLayout() {
    const auto *info = reinterpret_cast<const RttiMultiple *>(&typeid(std::__1::__shared_weak_count));
    const auto *guest = reinterpret_cast<const RttiMultiple *>(&typeid(CxxProbePrivate));
    return info->flags == 0 && info->count == 1 && info->bases[0].type == &typeid(std::__1::__shared_count)
        && info->bases[0].offsetFlags == 0 && guest->count == 1 && guest->bases[0].offsetFlags == 0;
}
extern "C" long long CxxVirtualLayout() {
    const auto *input = reinterpret_cast<const RttiMultiple *>(&typeid(std::istream));
    const auto *both = reinterpret_cast<const RttiMultiple *>(&typeid(std::iostream));
    return input->flags == 0 && input->count == 1 && input->bases[0].type == &typeid(std::ios)
        && input->bases[0].offsetFlags == (-24L * 256 + 3)
        && both->flags == 2 && both->count == 2 && both->bases[0].type == &typeid(std::istream)
        && both->bases[0].offsetFlags == 2 && both->bases[1].type == &typeid(std::ostream)
        && both->bases[1].offsetFlags == (16L * 256 + 2);
}
struct RttiPointer { const void *vptr; const char *name; unsigned flags; const std::type_info *pointee; };
extern "C" long long CxxPointerLayout() {
    const auto *info = reinterpret_cast<const RttiPointer *>(&typeid(char *));
    return info->flags == 0 && info->pointee == &typeid(char);
}
