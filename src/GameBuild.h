#pragma once
#include <Windows.h>
#include <cstdint>

// Verified against the two 7.3 executables. A launcher version label alone
// cannot select a native memory layout.
namespace GameBuild {
    enum class Region { CN, OS };
    struct Profile {
        Region region;
        const wchar_t* executable;
        std::uint32_t timestamp, imageSize;
        std::uintptr_t setActiveRva;
        unsigned uiModeOffset, inputModeOffset;
    };
    inline constexpr Profile CN73{ Region::CN, L"YuanShen.exe", 0x6B0FE040, 0x164BE000, 0x4C95C0, 0x348, 0x150 };
    inline constexpr Profile OS73{ Region::OS, L"GenshinImpact.exe", 0x6B0FEFC5, 0x164CB000, 0x4C12D0, 0x31C, 0x15C };

    inline const Profile* Match(const wchar_t* executable, const void* image) {
        const Profile* build = !_wcsicmp(executable, CN73.executable) ? &CN73 :
            !_wcsicmp(executable, OS73.executable) ? &OS73 : nullptr;
        if (!build || !image) return nullptr;
        const auto bytes = static_cast<const unsigned char*>(image);
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(bytes);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < sizeof(IMAGE_DOS_HEADER) ||
            dos->e_lfanew > 0x1000) return nullptr;
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(bytes + dos->e_lfanew);
        return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.Machine == IMAGE_FILE_MACHINE_AMD64 &&
            nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
            nt->FileHeader.TimeDateStamp == build->timestamp && nt->OptionalHeader.SizeOfImage == build->imageSize
            ? build : nullptr;
    }
}
