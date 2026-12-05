#include <windows.h>

// Microsoft's Agility loader reads these two exports from the process EXE.
// SDK 1.614.1 supplies OPTIONS19 and anisotropic point-mip filtering on host
// drivers that advertise it. Desktop loader docs: aka.ms/directx12agility.
extern "C" {
__declspec(dllexport) extern const UINT D3D12SDKVersion = 614;
__declspec(dllexport) const char* D3D12SDKPath = ".\\D3D12\\";
}
