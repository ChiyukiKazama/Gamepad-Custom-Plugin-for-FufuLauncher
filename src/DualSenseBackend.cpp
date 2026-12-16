#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include "MinHook.h"
#include "DualSenseBackend.h"
#include "DualSenseState.h"
#include "GameBuild.h"

namespace {
    // Rewired driver and element fields verified in the 7.3 native parser,
    // constructor, element update routines and dispose/transport path.
    struct DriverLayout {
        unsigned buttons, axes, hats, bluetooth;
        unsigned bufferLength, bufferData, buttonValue, buttonTime, axisValue;
        std::uintptr_t axisUpdate, hatUpdate, transport;
        unsigned bluetoothReportOffset;
    };
    constexpr DriverLayout CnLayout{ 0x18, 0x10, 0x30, 0x14E, 0x18, 0x10, 0x28, 0x20, 0x3C,
        0x14E4F7F0, 0x14EA3E30, 0x14E8F9B0, 0x3F };
    constexpr DriverLayout OsLayout{ 0x40, 0x30, 0x18, 0x115, 0x10, 0x18, 0x20, 0x28, 0x38,
        0x14E5DB90, 0x14EB1E90, 0x14E9DA00, 0x42 };
    constexpr unsigned Disposed = 0x50, Report = 0xA8, AxisTime = 0x28, HatValue = 0x38, HatTime = 0x30;
    const DriverLayout* g_Layout = nullptr;
    constexpr const char* ParseSignature =
        "41 56 56 57 55 53 48 83 EC 40 0F 29 74 24 30 66 0F 28 F3 44 89 "
        "C7 48 89 D3 48 89 CE 80 3D ? ? ? F0 00 0F 84 7C 02 00 00 45 "
        "31 F6 48 89 D9 31 D2 E8 ? ? ? FF 84 C0 74 13 44 89 F0 0F 28 "
        "74 24 30 48 83 C4 40 5B 5D 5F 5E 41 5E";
    constexpr const char* DisposeSignature =
        "56 53 48 83 EC 28 80 79 50 00 75 0E 48 89 CE 89 D3 E8 ? ? FB "
        "FF 84 DB 75 07 48 83 C4 28 5B 5E C3 48 89 F1 E8 ? C8 FF FF 80 "
        "BE ? ? 00 00 01 74 ? 48 8B 8E A8 00 00 00 48 85 C9";
    using Parse = bool (WINAPI*)(void*, const void*, int, double, void*);
    using Dispose = void (WINAPI*)(void*, bool, void*);
    Parse g_OriginalParse = nullptr;
    Dispose g_OriginalDispose = nullptr;
    void* g_ParseEntry = nullptr;
    void* g_DisposeEntry = nullptr;
    DualSenseBackend::Logger g_Log = nullptr;
    DualSenseBackend::Wanted g_Wanted = nullptr;
    DualSenseBackend::Observed g_Observed = nullptr;
    DualSenseBackend::Process g_Process = nullptr;
    DualSenseBackend::Disconnect g_Disconnect = nullptr;
    bool g_Prepared = false, g_InstallAttempted = false;
    std::atomic<unsigned> g_Traced{ 0 };
    std::mutex g_StateMutex;
    std::unordered_map<void*, unsigned> g_Disposing;

    void Log(const char* text) { if (g_Log) g_Log(text); }
    template<class T> T& Field(void* object, std::size_t offset) {
        return *reinterpret_cast<T*>(static_cast<unsigned char*>(object) + offset);
    }
    bool ReadState(void* driver, DualSenseState& state, bool& bluetooth) {
        __try {
            if (!driver || Field<unsigned char>(driver, Disposed)) return false;
            const auto buttons = Field<void*>(driver, g_Layout->buttons);
            const auto axes = Field<void*>(driver, g_Layout->axes);
            const auto hats = Field<void*>(driver, g_Layout->hats);
            const auto report = Field<void*>(driver, Report);
            if (!buttons || !axes || !hats || !report ||
                Field<std::size_t>(buttons, 0x18) != state.buttons.size() ||
                Field<std::size_t>(axes, 0x18) != state.axes.size() ||
                Field<std::size_t>(hats, 0x18) != 1 || Field<int>(report, g_Layout->bufferLength) != 64) return false;
            const auto bytes = Field<const unsigned char*>(report, g_Layout->bufferData);
            bluetooth = Field<unsigned char>(driver, g_Layout->bluetooth) != 0;
            if (!bytes || bytes[0] != (bluetooth ? 0x31 : 0x01)) return false;
            for (std::size_t index = 0; index < state.buttons.size(); ++index) {
                const auto element = Field<void*>(buttons, 0x20 + index * sizeof(void*));
                if (!element || Field<unsigned char>(element, g_Layout->buttonValue) > 1) return false;
                state.buttons[index] = Field<unsigned char>(element, g_Layout->buttonValue) != 0;
            }
            for (std::size_t index = 0; index < state.axes.size(); ++index) {
                const auto element = Field<void*>(axes, 0x20 + index * sizeof(void*));
                if (!element) return false;
                state.axes[index] = Field<int>(element, g_Layout->axisValue);
            }
            const auto hat = Field<void*>(hats, 0x20);
            if (!hat) return false;
            state.hat = Field<int>(hat, HatValue);
            return state.IsValid();
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool WriteChanges(void* driver, const DualSenseState& before, const DualSenseState& after, double time) {
        __try {
            const auto buttons = Field<void*>(driver, g_Layout->buttons);
            const auto axes = Field<void*>(driver, g_Layout->axes);
            for (std::size_t index = 0; index < after.buttons.size(); ++index) {
                if (before.buttons[index] == after.buttons[index]) continue;
                const auto element = Field<void*>(buttons, 0x20 + index * sizeof(void*));
                Field<unsigned char>(element, g_Layout->buttonValue) = after.buttons[index] ? 1 : 0;
                Field<double>(element, g_Layout->buttonTime) = time;
            }
            for (std::size_t index = 4; index < after.axes.size(); ++index) {
                if (before.axes[index] == after.axes[index]) continue;
                const auto element = Field<void*>(axes, 0x20 + index * sizeof(void*));
                Field<int>(element, g_Layout->axisValue) = after.axes[index];
                Field<double>(element, AxisTime) = time;
            }
            if (before.hat != after.hat) {
                const auto hats = Field<void*>(driver, g_Layout->hats);
                const auto element = Field<void*>(hats, 0x20);
                Field<int>(element, HatValue) = after.hat;
                Field<double>(element, HatTime) = time;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void TraceRejectedState(void* driver) {
        // Only bounded layout metadata; no HID payload, device ID or account data.
        unsigned long long buttons = 0, axes = 0, hats = 0;
        int reportLength = 0;
        __try {
            if (driver) {
                const auto buttonArray = Field<void*>(driver, g_Layout->buttons);
                const auto axisArray = Field<void*>(driver, g_Layout->axes);
                const auto hatArray = Field<void*>(driver, g_Layout->hats);
                const auto report = Field<void*>(driver, Report);
                if (buttonArray) buttons = Field<std::size_t>(buttonArray, 0x18);
                if (axisArray) axes = Field<std::size_t>(axisArray, 0x18);
                if (hatArray) hats = Field<std::size_t>(hatArray, 0x18);
                if (report) reportLength = Field<int>(report, g_Layout->bufferLength);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { reportLength = -1; }
        char text[192]{};
        sprintf_s(text, "DualSense parsed state rejected: buttons=%llu axes=%llu hats=%llu reportLength=%d",
            buttons, axes, hats, reportLength);
        Log(text);
    }
    bool WINAPI HookParse(void* driver, const void* report, int length, double timestamp, void* methodInfo) {
        // The game's parser validates/decodes the original report first. Never
        // rewrite HID packets, CRCs, gyro, touch coordinates or output effects.
        const bool result = g_OriginalParse(driver, report, length, timestamp, methodInfo);
        if (g_Observed) g_Observed();
        if (!result || !std::isfinite(timestamp)) {
            if (!(g_Traced.fetch_or(8u, std::memory_order_relaxed) & 8u))
                Log("DualSense parser reached, but game rejected report or timestamp was invalid");
            return result;
        }
        if (!g_Wanted || !g_Wanted()) return result;
        std::lock_guard<std::mutex> lock(g_StateMutex);
        if (g_Disposing.find(driver) != g_Disposing.end()) return result;
        DualSenseState state;
        bool bluetooth = false;
        if (!ReadState(driver, state, bluetooth)) {
            if (!(g_Traced.fetch_or(16u, std::memory_order_relaxed) & 16u)) TraceRejectedState(driver);
            return result;
        }
        const unsigned bit = bluetooth ? 2u : 1u;
        if (!(g_Traced.fetch_or(bit, std::memory_order_relaxed) & bit))
            Log(bluetooth ? "Game reads native DualSense Bluetooth reports" : "Game reads native DualSense USB reports");
        auto pad = state.ToGamepad();
        if (g_Process && g_Process(driver, pad)) {
            auto mapped = state;
            mapped.ApplyRoutedPad(pad);
            if (!WriteChanges(driver, state, mapped, timestamp) &&
                !(g_Traced.fetch_or(4u, std::memory_order_relaxed) & 4u))
                Log("DualSense state write unavailable; native input layout needs verification");
        }
        return result;
    }
    void BeginDispose(void* driver) {
        std::lock_guard<std::mutex> lock(g_StateMutex);
        ++g_Disposing[driver];
        if (g_Disconnect) g_Disconnect(driver);
    }
    void EndDispose(void* driver) {
        std::lock_guard<std::mutex> lock(g_StateMutex);
        const auto found = g_Disposing.find(driver);
        if (found != g_Disposing.end() && !--found->second) g_Disposing.erase(found);
    }
    void WINAPI HookDispose(void* driver, bool disposing, void* methodInfo) {
        BeginDispose(driver);
        // No plugin mutex is held while the game tears down its HID reader.
        __try { g_OriginalDispose(driver, disposing, methodInfo); }
        __finally { EndDispose(driver); }
    }
    bool CheckBody(const unsigned char* parser, const unsigned char* dispose, const DriverLayout& layout) {
        __try {
            const auto image = reinterpret_cast<const unsigned char*>(GetModuleHandleW(nullptr));
            const auto isEntry = [](const unsigned char* code) {
                DWORD64 base = 0;
                const auto fn = RtlLookupFunctionEntry(reinterpret_cast<DWORD64>(code), &base, nullptr);
                return fn && base + fn->BeginAddress == reinterpret_cast<DWORD64>(code);
            };
            if (!isEntry(parser) || !isEntry(dispose) || parser[0xB4] != 0xE8 || parser[0x136] != 0xE8)
                return false;
            const auto buttons = parser + 0xB9 + *reinterpret_cast<const int*>(parser + 0xB5);
            const auto buffer = parser + 0x13B + *reinterpret_cast<const int*>(parser + 0x137);
            if (!isEntry(buffer) || !isEntry(buttons) || buttons[0x61] != 0xE8) return false;
            const auto writeButton = buttons + 0x66 + *reinterpret_cast<const int*>(buttons + 0x62);
            const auto axis = image + layout.axisUpdate;
            const auto hat = image + layout.hatUpdate;
            const auto transport = image + layout.transport;
            if (!isEntry(axis) || !isEntry(hat) || !isEntry(transport)) return false;
            // The parser now shares a loop for five element arrays. Validate the
            // first two loads (axes and hats), the buffer and each write layout.
            return !std::memcmp(parser + 0x4D, "\x48\x8B\x8E\xA8\0\0\0", 7) &&
                !std::memcmp(dispose + 0x32, "\x48\x8B\x8E\xA8\0\0\0", 7) &&
                !std::memcmp(dispose + 6, "\x80\x79\x50\0", 4) &&
                !std::memcmp(buffer + 0x13, "\x39\x51", 2) && buffer[0x15] == layout.bufferLength &&
                !std::memcmp(buffer + 0x18, "\x48\x8B\x49", 3) && buffer[0x1B] == layout.bufferData &&
                !std::memcmp(parser + 0xB9, "\x48\x8B\x56", 3) && parser[0xBC] == layout.axes &&
                !std::memcmp(parser + 0xCD, "\x48\x8B\x56", 3) && parser[0xD0] == layout.hats &&
                !std::memcmp(buttons + 0x2F, "\x48\x8B\x46", 3) && buttons[0x32] == layout.buttons &&
                !std::memcmp(writeButton, "\x88\x51", 2) && writeButton[2] == layout.buttonValue &&
                !std::memcmp(writeButton + 3, "\xF2\x0F\x11\x51", 4) && writeButton[7] == layout.buttonTime &&
                !std::memcmp(axis + 0x2C, "\xF2\x0F\x11\x76\x28", 5) &&
                !std::memcmp(axis + 0x74, "\x89\x5E", 2) && axis[0x76] == layout.axisValue &&
                !std::memcmp(hat + 0x2C, "\xF2\x0F\x11\x76\x30", 5) &&
                !std::memcmp(hat + 0x47, "\x89\x5E\x38", 3) &&
                !std::memcmp(transport + 0x16, "\x80\xBE", 2) &&
                *reinterpret_cast<const unsigned*>(transport + 0x18) == layout.bluetooth &&
                transport[0x1C] == 1 &&
                !std::memcmp(transport + layout.bluetoothReportOffset, "\x41\xB0\x31\xE8", 4);
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
}

void DualSenseBackend::Configure(Logger log, Wanted wanted, Observed observed, Process process, Disconnect disconnect) {
    g_Log = log; g_Wanted = wanted; g_Observed = observed; g_Process = process; g_Disconnect = disconnect;
}
void DualSenseBackend::Prepare(Resolver resolve, const GameBuild::Profile& build) {
    if (g_Prepared) return;
    g_Prepared = true;
    const bool overseas = build.region == GameBuild::Region::OS;
    const auto& layout = overseas ? OsLayout : CnLayout;
    g_ParseEntry = resolve(ParseSignature);
    g_DisposeEntry = resolve(DisposeSignature);
    if (!g_ParseEntry || !g_DisposeEntry || !CheckBody(static_cast<const unsigned char*>(g_ParseEntry),
        static_cast<const unsigned char*>(g_DisposeEntry), layout)) {
        g_ParseEntry = nullptr; g_DisposeEntry = nullptr;
        Log("DualSense driver signatures/layout absent or ambiguous; native adapter inactive");
        return;
    }
    g_Layout = &layout;
}
void DualSenseBackend::Install() {
    if (!g_ParseEntry || !g_DisposeEntry || g_InstallAttempted) return;
    g_InstallAttempted = true;
    if (MH_CreateHook(g_ParseEntry, reinterpret_cast<void*>(&HookParse),
        reinterpret_cast<void**>(&g_OriginalParse)) != MH_OK ||
        MH_CreateHook(g_DisposeEntry, reinterpret_cast<void*>(&HookDispose),
            reinterpret_cast<void**>(&g_OriginalDispose)) != MH_OK ||
        MH_EnableHook(g_DisposeEntry) != MH_OK || MH_EnableHook(g_ParseEntry) != MH_OK) {
        if (g_OriginalParse) { MH_DisableHook(g_ParseEntry); MH_RemoveHook(g_ParseEntry); }
        if (g_OriginalDispose) { MH_DisableHook(g_DisposeEntry); MH_RemoveHook(g_DisposeEntry); }
        Log("DualSense driver hooks unavailable; XInput backend remains available");
        return;
    }
    Log("Native DualSense USB/Bluetooth adapter ready; reports and output effects remain game-owned");
}
