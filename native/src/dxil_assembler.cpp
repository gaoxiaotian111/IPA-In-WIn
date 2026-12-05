#include "dxil_assembler.h"
#include <windows.h>
#include <wrl/client.h>
#include <dxcapi.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace ipa {
namespace fs = std::filesystem;
namespace {
using Microsoft::WRL::ComPtr;
fs::path find_compiler() {
    // Beside the runner, then the workspace copy, then the newest Windows SDK.
    std::wstring exe(32768, 0);
    exe.resize(GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size())));
    for (auto directory = fs::path(exe).parent_path(); directory.has_relative_path(); directory = directory.parent_path()) {
        for (auto name : {L"dxc/dxcompiler.dll", L"dxc/bin/x64/dxcompiler.dll", L"native-deps/dxc/bin/x64/dxcompiler.dll"})
            if (auto path = directory / name; fs::is_regular_file(path)) return path;
    }
    std::wstring programs(32768, 0);
    programs.resize(GetEnvironmentVariableW(L"ProgramFiles(x86)", programs.data(), DWORD(programs.size())));
    const fs::path root = fs::path(programs) / L"Windows Kits/10/bin";
    std::error_code ec;
    std::vector<std::pair<std::vector<int>, fs::path>> found;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
        const auto path = entry.path() / L"x64/dxcompiler.dll";
        if (!fs::is_regular_file(path)) continue;
        std::vector<int> version;
        for (const auto& c : entry.path().filename().wstring()) {
            if (version.empty() || c == L'.') version.push_back(0);
            if (c >= L'0' && c <= L'9') version.back() = version.back() * 10 + (c - L'0');
        }
        found.push_back({std::move(version), path});
    }
    if (found.empty()) throw std::runtime_error("dxcompiler.dll is missing (Windows SDK or .build/native-deps/dxc)");
    return std::max_element(found.begin(), found.end())->second;
}
struct Library {
    fs::path path = find_compiler();
    DxcCreateInstanceProc create = nullptr;
    Library() {
        const auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
        if (module) create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
        if (!create) throw std::runtime_error("cannot load " + path.string());
    }
};
const Library& library() { static const Library instance; return instance; }
std::string message(IDxcOperationResult* result) {
    ComPtr<IDxcBlobEncoding> errors;
    if (!result || FAILED(result->GetErrorBuffer(&errors)) || !errors) return "no message";
    return {static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()};
}
} // namespace

fs::path dxil_compiler() { return library().path; }

std::vector<uint8_t> assemble_dxil(const std::string& text) {
    struct Tools { ComPtr<IDxcUtils> utils; ComPtr<IDxcAssembler> assembler; ComPtr<IDxcValidator> validator; };
    // Reused, never destroyed. DXC cannot release them in a thread's or the process's teardown.
    static std::mutex mutex;
    static auto& idle = *new std::vector<std::unique_ptr<Tools>>;
    std::unique_ptr<Tools> held;
    {
        std::lock_guard lock(mutex);
        if (!idle.empty()) { held = std::move(idle.back()); idle.pop_back(); }
    }
    if (!held) held = std::make_unique<Tools>();
    auto& tools = *held;
    if (!tools.validator) {
        const auto create = library().create;
        if (FAILED(create(CLSID_DxcUtils, IID_PPV_ARGS(&tools.utils))) || FAILED(create(CLSID_DxcAssembler, IID_PPV_ARGS(&tools.assembler))) ||
            FAILED(create(CLSID_DxcValidator, IID_PPV_ARGS(&tools.validator)))) throw std::runtime_error("DXC assembler interfaces");
    }
    ComPtr<IDxcBlobEncoding> source;
    ComPtr<IDxcOperationResult> result;
    ComPtr<IDxcBlob> container;
    HRESULT status = E_FAIL;
    if (FAILED(tools.utils->CreateBlob(text.data(), UINT32(text.size()), DXC_CP_UTF8, &source)) ||
        FAILED(tools.assembler->AssembleToContainer(source.Get(), &result)) || FAILED(result->GetStatus(&status)) || FAILED(status) ||
        FAILED(result->GetResult(&container)) || !container) throw std::runtime_error("DXIL assembly: " + message(result.Get()));
    result.Reset();
    if (FAILED(tools.validator->Validate(container.Get(), DxcValidatorFlags_InPlaceEdit, &result)) || FAILED(result->GetStatus(&status)) ||
        FAILED(status)) throw std::runtime_error("DXIL validation: " + message(result.Get()));
    const auto* bytes = static_cast<const uint8_t*>(container->GetBufferPointer());
    std::vector<uint8_t> dxil(bytes, bytes + container->GetBufferSize());
    std::lock_guard lock(mutex);
    idle.push_back(std::move(held));
    return dxil;
}
} // namespace ipa
