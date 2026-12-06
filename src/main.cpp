// Whisky YAAGL FPS unlock helper.
//
// This program runs inside the game's Wine prefix. It only opens the game
// process while the feature is enabled, writes the configured frame-rate cap,
// and restores the original value before exiting.
//
// The address resolution follows the MIT-licensed Genshin FPS Unlocker:
// https://github.com/34736384/genshin-fps-unlock

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kAppName[] = L"whisky-yaagl-fps-unlock";
constexpr wchar_t kVersion[] = L"0.1.4";
constexpr DWORD kPollIntervalMs = 250;
constexpr DWORD kStatusIntervalMs = 1000;
constexpr DWORD kGameStartTimeoutMs = 10 * 60 * 1000;
constexpr DWORD kOpenProcessRetryMs = 30 * 1000;
constexpr DWORD kGameReadyTimeoutMs = 10 * 60 * 1000;
constexpr DWORD kProcessSettleMs = 3000;
constexpr DWORD kWindowSettleMs = 3000;
constexpr DWORD kNoWindowFallbackMs = 30000;

struct Options {
    std::wstring configPath;
    std::wstring statusPath;
    std::wstring logPath;
    std::wstring instance;
};

struct Config {
    bool enabled = false;
    int targetFps = 120;
    bool powerSave = false;
};

std::string Utf8(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }

    const int size = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }

    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::string ReadTextFile(const std::wstring& path) {
    HANDLE file = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 || size.QuadPart > 1024 * 1024) {
        CloseHandle(file);
        return {};
    }

    std::string result(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    const bool ok = ReadFile(file, result.data(), static_cast<DWORD>(result.size()), &read, nullptr) != FALSE;
    CloseHandle(file);
    if (!ok) {
        return {};
    }
    result.resize(read);
    return result;
}

bool WriteTextFile(const std::wstring& path, const std::string& contents) {
    const std::wstring temporary = path + L".tmp";
    HANDLE file = CreateFileW(
        temporary.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    const bool ok = WriteFile(
        file,
        contents.data(),
        static_cast<DWORD>(contents.size()),
        &written,
        nullptr) != FALSE && written == contents.size();
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(temporary.c_str());
        return false;
    }

    if (!MoveFileExW(
            temporary.c_str(),
            path.c_str(),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

bool JsonFindValue(const std::string& json, const char* key, size_t& valueOffset) {
    const std::string needle = std::string("\"") + key + "\"";
    size_t keyOffset = json.find(needle);
    if (keyOffset == std::string::npos) {
        return false;
    }

    size_t colon = json.find(':', keyOffset + needle.size());
    if (colon == std::string::npos) {
        return false;
    }

    valueOffset = colon + 1;
    while (valueOffset < json.size() &&
           (json[valueOffset] == ' ' || json[valueOffset] == '\t' ||
            json[valueOffset] == '\r' || json[valueOffset] == '\n')) {
        ++valueOffset;
    }
    return valueOffset < json.size();
}

bool JsonBool(const std::string& json, const char* key, bool fallback) {
    size_t offset = 0;
    if (!JsonFindValue(json, key, offset)) {
        return fallback;
    }
    if (json.compare(offset, 4, "true") == 0) {
        return true;
    }
    if (json.compare(offset, 5, "false") == 0) {
        return false;
    }
    return fallback;
}

int JsonInt(const std::string& json, const char* key, int fallback) {
    size_t offset = 0;
    if (!JsonFindValue(json, key, offset)) {
        return fallback;
    }

    char* end = nullptr;
    const long value = std::strtol(json.c_str() + offset, &end, 10);
    if (end == json.c_str() + offset) {
        return fallback;
    }
    return static_cast<int>(value);
}

Config ReadConfig(const std::wstring& path) {
    const std::string json = ReadTextFile(path);
    Config config;
    if (json.empty()) {
        config.enabled = false;
        return config;
    }

    config.enabled = JsonBool(json, "enabled", false);
    config.targetFps = std::clamp(JsonInt(json, "targetFps", 120), 10, 240);
    config.powerSave = JsonBool(json, "powerSave", false);
    return config;
}

std::string JsonEscape(const std::string& value) {
    std::string result;
    result.reserve(value.size() + 8);
    for (const char c : value) {
        switch (c) {
        case '\\':
            result += "\\\\";
            break;
        case '"':
            result += "\\\"";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            result += c;
            break;
        }
    }
    return result;
}

void AppendLog(const Options& options, const std::string& message) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    char timestamp[64]{};
    std::snprintf(
        timestamp,
        sizeof(timestamp),
        "%04u-%02u-%02u %02u:%02u:%02u",
        time.wYear,
        time.wMonth,
        time.wDay,
        time.wHour,
        time.wMinute,
        time.wSecond);

    const std::string line = std::string(timestamp) + " " + message + "\r\n";
    HANDLE file = CreateFileW(
        options.logPath.c_str(),
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return;
    }

    SetFilePointer(file, 0, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(file, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    CloseHandle(file);
}

void WriteStatus(
    const Options& options,
    const char* state,
    DWORD pid,
    int currentFps,
    int originalFps,
    const std::string& message) {
    std::string json;
    json += "{\n";
    json += "  \"state\": \"" + JsonEscape(state) + "\",\n";
    json += "  \"pid\": " + std::to_string(pid) + ",\n";
    json += "  \"currentFps\": " + std::to_string(currentFps) + ",\n";
    json += "  \"originalFps\": " + std::to_string(originalFps) + ",\n";
    json += "  \"version\": \"" + Utf8(kVersion) + "\",\n";
    json += "  \"message\": \"" + JsonEscape(message) + "\"\n";
    json += "}\n";

    if (!WriteTextFile(options.statusPath, json)) {
        AppendLog(options, "failed to write status file");
    }
}

std::string LastErrorText(const char* api) {
    const DWORD error = GetLastError();
    LPWSTR message = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        error,
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&message),
        0,
        nullptr);

    std::string detail = api;
    detail += " failed (";
    detail += std::to_string(error);
    detail += ")";
    if (length != 0 && message != nullptr) {
        std::wstring wide(message, length);
        while (!wide.empty() && (wide.back() == L'\r' || wide.back() == L'\n')) {
            wide.pop_back();
        }
        const std::string text = Utf8(wide);
        if (!text.empty()) {
            detail += ": ";
            detail += text;
        }
    }
    if (message != nullptr) {
        LocalFree(message);
    }
    return detail;
}

bool IsGameExecutable(const wchar_t* name) {
    return _wcsicmp(name, L"GenshinImpact.exe") == 0 ||
           _wcsicmp(name, L"YuanShen.exe") == 0;
}

DWORD FindGameProcess() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD result = 0;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (IsGameExecutable(entry.szExeFile)) {
                result = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return result;
}

bool IsProcessAlive(DWORD pid) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return true;
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ProcessID == pid) {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }

    CloseHandle(snapshot);
    return found;
}

bool ProcessExited(HANDLE process, DWORD pid) {
    const DWORD wait = WaitForSingleObject(process, 0);
    return wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED ||
           (wait == WAIT_FAILED && !IsProcessAlive(pid));
}

// During early startup the resolved slot still contains -1. Writing the
// configured cap at that point can make the game abort with exit code 5.
bool IsPlausibleFps(int value) {
    return value > 0 && value <= 1000;
}

uintptr_t FindMainModuleBase(DWORD pid) {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        uintptr_t first = 0;
        if (Module32FirstW(snapshot, &entry)) {
            do {
                if (first == 0) {
                    first = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                }
                if (IsGameExecutable(entry.szModule)) {
                    first = reinterpret_cast<uintptr_t>(entry.modBaseAddr);
                    break;
                }
            } while (Module32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
        if (first != 0) {
            return first;
        }
    }

    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (process == nullptr) {
        return 0;
    }

    HMODULE modules[1024]{};
    DWORD needed = 0;
    uintptr_t base = 0;
    if (EnumProcessModules(process, modules, sizeof(modules), &needed) && needed >= sizeof(HMODULE)) {
        base = reinterpret_cast<uintptr_t>(modules[0]);
    }
    CloseHandle(process);
    return base;
}

bool ReadRemote(HANDLE process, uintptr_t address, void* buffer, size_t size) {
    SIZE_T read = 0;
    return ReadProcessMemory(
               process,
               reinterpret_cast<LPCVOID>(address),
               buffer,
               size,
               &read) != FALSE &&
           read == size;
}

bool ResolveFpsAddress(
    HANDLE process,
    uintptr_t moduleBase,
    uintptr_t& fpsAddress,
    int& originalFps,
    std::string& error) {
    IMAGE_DOS_HEADER dos{};
    if (!ReadRemote(process, moduleBase, &dos, sizeof(dos)) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE) {
        error = "failed to read DOS header";
        return false;
    }

    IMAGE_NT_HEADERS64 nt{};
    if (!ReadRemote(process, moduleBase + dos.e_lfanew, &nt, sizeof(nt)) ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        error = "failed to read NT headers";
        return false;
    }

    const WORD sectionCount = nt.FileHeader.NumberOfSections;
    if (sectionCount == 0 || sectionCount > 128) {
        error = "invalid section count";
        return false;
    }

    const uintptr_t sectionTable =
        moduleBase + dos.e_lfanew + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) +
        nt.FileHeader.SizeOfOptionalHeader;
    std::vector<IMAGE_SECTION_HEADER> sections(sectionCount);
    if (!ReadRemote(
            process,
            sectionTable,
            sections.data(),
            sections.size() * sizeof(IMAGE_SECTION_HEADER))) {
        error = "failed to read section table";
        return false;
    }

    const IMAGE_SECTION_HEADER* il2cpp = nullptr;
    for (const auto& section : sections) {
        char name[9]{};
        std::memcpy(name, section.Name, 8);
        if (std::strcmp(name, "il2cpp") == 0 || std::strcmp(name, ".il2cpp") == 0) {
            il2cpp = &section;
            break;
        }
    }

    if (il2cpp == nullptr) {
        error = "il2cpp section not found";
        return false;
    }

    const uintptr_t sectionBase = moduleBase + il2cpp->VirtualAddress;
    size_t sectionSize = il2cpp->Misc.VirtualSize;
    if (sectionSize == 0) {
        sectionSize = il2cpp->SizeOfRawData;
    }
    if (sectionSize < 16 || sectionSize > 1024ull * 1024ull * 1024ull) {
        error = "invalid il2cpp section size";
        return false;
    }

    std::vector<uint8_t> data(sectionSize);
    constexpr size_t chunkSize = 4 * 1024 * 1024;
    for (size_t offset = 0; offset < sectionSize; offset += chunkSize) {
        const size_t size = std::min(chunkSize, sectionSize - offset);
        if (!ReadRemote(process, sectionBase + offset, data.data() + offset, size)) {
            error = "failed to read il2cpp section";
            return false;
        }
    }

    constexpr uint8_t pattern[] = {0xB9, 0x3C, 0x00, 0x00, 0x00, 0xE8};
    const auto followRemoteBranch = [&](uintptr_t instruction, uintptr_t& target, uint8_t& opcode) -> bool {
        uint8_t code[5]{};
        if (!ReadRemote(process, instruction, code, sizeof(code))) {
            return false;
        }
        if (code[0] != 0xE8 && code[0] != 0xE9) {
            return false;
        }
        int32_t displacement = 0;
        std::memcpy(&displacement, code + 1, sizeof(displacement));
        const int64_t next = static_cast<int64_t>(instruction) + 5 + displacement;
        if (next <= 0) {
            return false;
        }
        target = static_cast<uintptr_t>(next);
        opcode = code[0];
        return true;
    };

    for (size_t offset = 0; offset + sizeof(pattern) <= data.size(); ++offset) {
        if (std::memcmp(data.data() + offset, pattern, sizeof(pattern)) != 0) {
            continue;
        }

        // The call target may live outside .il2cpp (for example in .text), so
        // follow the branch chain through the remote process rather than
        // restricting it to the scanned section.
        const uintptr_t callInstruction = sectionBase + offset + 5;
        uintptr_t first = 0;
        uint8_t opcode = 0;
        if (!followRemoteBranch(callInstruction, first, opcode) || opcode != 0xE8) {
            continue;
        }

        uint8_t firstOpcode = 0;
        if (!ReadRemote(process, first, &firstOpcode, 1) || firstOpcode != 0xE9) {
            continue;
        }

        uintptr_t rip = first;
        int guard = 0;
        while (true) {
            uint8_t byte = 0;
            if (!ReadRemote(process, rip, &byte, 1) ||
                (byte != 0xE8 && byte != 0xE9)) {
                break;
            }

            uintptr_t next = 0;
            if (!followRemoteBranch(rip, next, opcode) || ++guard > 32) {
                break;
            }
            rip = next;
        }

        uint8_t tail[6]{};
        if (!ReadRemote(process, rip, tail, sizeof(tail))) {
            continue;
        }

        int32_t displacement = 0;
        std::memcpy(&displacement, tail + 2, sizeof(displacement));
        const int64_t targetOffset = static_cast<int64_t>(rip) + 6 + displacement;
        if (targetOffset < 0) {
            continue;
        }

        const uintptr_t candidate = static_cast<uintptr_t>(targetOffset);
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQueryEx(
                process,
                reinterpret_cast<LPCVOID>(candidate),
                &info,
                sizeof(info)) == 0) {
            continue;
        }
        if (info.State != MEM_COMMIT) {
            continue;
        }

        const DWORD protection = info.Protect & 0xFF;
        if (protection != PAGE_READWRITE &&
            protection != PAGE_WRITECOPY &&
            protection != PAGE_EXECUTE_READWRITE &&
            protection != PAGE_EXECUTE_WRITECOPY) {
            continue;
        }

        int value = 0;
        if (!ReadRemote(process, candidate, &value, sizeof(value))) {
            continue;
        }

        fpsAddress = candidate;
        originalFps = value;
        return true;
    }

    error = "outdated pattern";
    return false;
}

// Open a write-capable handle only for the duration of the write. Genshin's
// protection reacts to long-lived VM_WRITE handles, so the helper must never
// keep one open while the game is running.
bool WriteFps(DWORD pid, uintptr_t address, int value, std::string& error) {
    HANDLE process = OpenProcess(
        PROCESS_VM_WRITE | PROCESS_VM_OPERATION | PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE,
        pid);
    if (process == nullptr) {
        error = LastErrorText("OpenProcess(write)");
        return false;
    }

    SIZE_T written = 0;
    const bool ok = WriteProcessMemory(
                        process,
                        reinterpret_cast<LPVOID>(address),
                        &value,
                        sizeof(value),
                        &written) != FALSE &&
                    written == sizeof(value);
    if (!ok) {
        error = LastErrorText("WriteProcessMemory");
    }
    CloseHandle(process);
    return ok;
}

HWND FindGameWindow(DWORD pid) {
    struct Search {
        DWORD pid;
        HWND window;
    } search{pid, nullptr};

    EnumWindows(
        [](HWND window, LPARAM parameter) -> BOOL {
            auto* search = reinterpret_cast<Search*>(parameter);
            DWORD owner = 0;
            GetWindowThreadProcessId(window, &owner);
            if (owner != search->pid) {
                return TRUE;
            }

            wchar_t className[64]{};
            const int length = GetClassNameW(window, className, static_cast<int>(std::size(className)));
            if (length > 0 && _wcsicmp(className, L"UnityWndClass") == 0) {
                search->window = window;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));

    return search.window;
}

std::wstring MutexName(const Options& options) {
    std::wstring instance = options.instance;
    for (wchar_t& character : instance) {
        if (!iswalnum(character) && character != L'-' && character != L'_') {
            character = L'_';
        }
    }
    if (instance.empty()) {
        instance = L"default";
    }
    return L"Local\\WhiskyYaaglFpsUnlock_" + instance;
}

Options ParseOptions() {
    Options options;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return options;
    }

    for (int index = 1; index < argc; ++index) {
        const std::wstring argument = argv[index];
        const auto value = [&](std::wstring& destination) {
            if (index + 1 < argc) {
                destination = argv[++index];
            }
        };

        if (argument == L"--config") {
            value(options.configPath);
        } else if (argument == L"--status") {
            value(options.statusPath);
        } else if (argument == L"--log") {
            value(options.logPath);
        } else if (argument == L"--instance") {
            value(options.instance);
        }
    }

    LocalFree(argv);
    return options;
}

int Run(const Options& options) {
    AppendLog(options, "helper starting");
    WriteStatus(options, "waiting", 0, 0, 0, "");

    const DWORD started = GetTickCount();
    DWORD pid = 0;
    while (pid == 0) {
        const Config config = ReadConfig(options.configPath);
        if (!config.enabled) {
            WriteStatus(options, "disabled", 0, 0, 0, "");
            AppendLog(options, "disabled before game start");
            return 0;
        }

        pid = FindGameProcess();
        if (pid != 0) {
            break;
        }

        if (GetTickCount() - started > kGameStartTimeoutMs) {
            const std::string message = "timed out waiting for Genshin Impact";
            WriteStatus(options, "error", 0, 0, 0, message);
            AppendLog(options, message);
            return 1;
        }
        Sleep(500);
    }

    const DWORD processFoundAt = GetTickCount();

    // Do not touch the game process during its early startup. Wait for its
    // Unity window first; attaching after the window has been stable matches
    // attaching to an already-running game and avoids the exit-code-5 path.
    DWORD windowReadySince = 0;
    DWORD lastPreOpenStatus = 0;
    while (true) {
        const Config config = ReadConfig(options.configPath);
        if (!config.enabled) {
            WriteStatus(options, "disabled", pid, 0, 0, "");
            AppendLog(options, "disabled while waiting for game window");
            return 0;
        }

        if (!IsProcessAlive(pid)) {
            WriteStatus(options, "gameExited", pid, 0, 0, "");
            AppendLog(options, "game process exited before its window appeared");
            return 0;
        }

        HWND window = FindGameWindow(pid);
        const bool windowVisible = window != nullptr && IsWindowVisible(window);
        const DWORD now = GetTickCount();
        if (windowVisible) {
            if (windowReadySince == 0) {
                windowReadySince = now;
            }
        } else {
            windowReadySince = 0;
        }

        const bool windowReady =
            windowVisible && now - windowReadySince >= kWindowSettleMs;
        const bool fallbackReady = now - processFoundAt >= kNoWindowFallbackMs;
        if (windowReady || fallbackReady) {
            AppendLog(options, "game window is ready; opening process");
            break;
        }

        if (now - processFoundAt > kGameReadyTimeoutMs) {
            const std::string message = "timed out waiting for game window";
            WriteStatus(options, "error", pid, 0, 0, message);
            AppendLog(options, message);
            return 1;
        }

        if (now - lastPreOpenStatus >= kStatusIntervalMs) {
            WriteStatus(options, "waiting", pid, 0, 0, "waiting for game window");
            lastPreOpenStatus = now;
        }
        Sleep(500);
    }

    const DWORD openStarted = GetTickCount();
    HANDLE process = nullptr;
    while (true) {
        process = OpenProcess(
            PROCESS_VM_READ | PROCESS_QUERY_INFORMATION |
                PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
            FALSE,
            pid);
        if (process != nullptr) {
            break;
        }

        const Config config = ReadConfig(options.configPath);
        if (!config.enabled) {
            WriteStatus(options, "disabled", pid, 0, 0, "");
            AppendLog(options, "disabled while waiting for process access");
            return 0;
        }

        if (GetTickCount() - openStarted > kOpenProcessRetryMs) {
            const std::string message = LastErrorText("OpenProcess");
            WriteStatus(options, "error", pid, 0, 0, message);
            AppendLog(options, message);
            return 1;
        }
        Sleep(500);
    }

    const uintptr_t moduleBase = FindMainModuleBase(pid);
    if (moduleBase == 0) {
        const std::string message = "failed to locate game module";
        WriteStatus(options, "error", pid, 0, 0, message);
        AppendLog(options, message);
        CloseHandle(process);
        return 1;
    }

    uintptr_t fpsAddress = 0;
    int originalFps = 0;
    std::string error;
    if (!ResolveFpsAddress(process, moduleBase, fpsAddress, originalFps, error)) {
        WriteStatus(options, "error", pid, 0, 0, error);
        AppendLog(options, error);
        CloseHandle(process);
        return 1;
    }

    // Wait until the game has finished its early initialization. At this
    // point the frame-rate slot is still -1 on a cold start; writing to it
    // there makes Genshin exit with code 5. Require a plausible value and,
    // when available, a visible Unity window that has been stable for a
    // moment before attaching.
    DWORD readySince = 0;
    DWORD windowSince = 0;
    DWORD lastWaitingStatus = 0;
    while (true) {
        const Config config = ReadConfig(options.configPath);
        if (!config.enabled) {
            WriteStatus(options, "disabled", pid, 0, 0, "");
            AppendLog(options, "disabled while waiting for game to become ready");
            CloseHandle(process);
            return 0;
        }

        if (ProcessExited(process, pid)) {
            WriteStatus(options, "gameExited", pid, 0, 0, "");
            AppendLog(options, "game process exited before it became ready");
            CloseHandle(process);
            return 0;
        }

        int value = 0;
        const bool valid =
            ReadRemote(process, fpsAddress, &value, sizeof(value)) && IsPlausibleFps(value);
        HWND window = FindGameWindow(pid);
        const bool windowVisible = window != nullptr && IsWindowVisible(window);
        const DWORD now = GetTickCount();

        if (valid && now - processFoundAt >= kProcessSettleMs) {
            if (readySince == 0) {
                readySince = now;
            }
            if (windowVisible) {
                if (windowSince == 0) {
                    windowSince = now;
                }
            } else {
                windowSince = 0;
            }

            const bool windowReady =
                windowVisible && now - windowSince >= kWindowSettleMs;
            const bool fallbackReady =
                !windowVisible && now - readySince >= kNoWindowFallbackMs;
            if (windowReady || fallbackReady) {
                originalFps = value;
                break;
            }
        } else {
            readySince = 0;
            windowSince = 0;
        }

        if (now - processFoundAt > kGameReadyTimeoutMs) {
            const std::string message = "timed out waiting for game to finish loading";
            WriteStatus(options, "error", pid, 0, 0, message);
            AppendLog(options, message);
            CloseHandle(process);
            return 1;
        }

        if (now - lastWaitingStatus >= kStatusIntervalMs) {
            WriteStatus(options, "waiting", pid, 0, 0, "waiting for game to finish loading");
            lastWaitingStatus = now;
        }
        Sleep(500);
    }

    AppendLog(
        options,
        "attached pid=" + std::to_string(pid) +
            " originalFps=" + std::to_string(originalFps) +
            " address=0x" + [&] {
                char buffer[32]{};
                std::snprintf(buffer, sizeof(buffer), "%llx", static_cast<unsigned long long>(fpsAddress));
                return std::string(buffer);
            }());

    // The scan and the ready check above need a readable handle, but the
    // steady-state monitor does not. Close it before entering the world so
    // the game never sees a long-lived handle to its process.
    CloseHandle(process);
    process = nullptr;

    HWND gameWindow = FindGameWindow(pid);
    int displayedFps = originalFps;
    int appliedFps = -1;
    int lastFailedTarget = -1;
    int lastStatusFps = -1;
    DWORD lastStatus = 0;
    while (true) {
        const Config config = ReadConfig(options.configPath);
        if (!config.enabled) {
            if (appliedFps < 0 || appliedFps == originalFps) {
                WriteStatus(options, "disabled", pid, originalFps, originalFps, "");
                AppendLog(options, "disabled without changing the frame-rate limit");
                return 0;
            }
            if (WriteFps(pid, fpsAddress, originalFps, error)) {
                WriteStatus(options, "disabled", pid, originalFps, originalFps, "");
                AppendLog(options, "restored original frame-rate limit");
            } else {
                WriteStatus(options, "error", pid, appliedFps, originalFps, error);
                AppendLog(options, error);
            }
            return 0;
        }

        if (!IsProcessAlive(pid)) {
            WriteStatus(options, "gameExited", pid, 0, originalFps, "");
            AppendLog(options, "game process exited");
            return 0;
        }

        int targetFps = std::clamp(config.targetFps, 10, 240);
        if (config.powerSave) {
            if (gameWindow == nullptr || !IsWindow(gameWindow)) {
                gameWindow = FindGameWindow(pid);
            }
            if (gameWindow != nullptr && GetForegroundWindow() != gameWindow) {
                targetFps = 10;
            }
        }

        if (appliedFps < 0 && targetFps == originalFps) {
            // Nothing to do until the target actually differs from the
            // value the game already uses.
            appliedFps = originalFps;
            displayedFps = originalFps;
        } else if (targetFps != appliedFps) {
            if (WriteFps(pid, fpsAddress, targetFps, error)) {
                appliedFps = targetFps;
                displayedFps = targetFps;
                lastFailedTarget = -1;
                AppendLog(
                    options,
                    "applied frame-rate limit " + std::to_string(targetFps) +
                        " (original " + std::to_string(originalFps) + ")");
            } else if (appliedFps < 0) {
                // The first write is what makes the feature work. Report it
                // instead of silently continuing with the original cap.
                WriteStatus(options, "error", pid, 0, originalFps, error);
                AppendLog(options, error);
                return 1;
            } else if (targetFps != lastFailedTarget) {
                // A later live change (for example power save) may be
                // rejected once the game protects the slot. Keep the value
                // that is already applied and do not retry every poll.
                lastFailedTarget = targetFps;
                AppendLog(options, "could not update frame-rate limit: " + error);
            }
        }

        const DWORD now = GetTickCount();
        if (lastStatusFps != displayedFps || now - lastStatus >= kStatusIntervalMs) {
            WriteStatus(options, "attached", pid, displayedFps, originalFps, "");
            lastStatusFps = displayedFps;
            lastStatus = now;
        }

        Sleep(kPollIntervalMs);
    }
}

}  // namespace

int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    const Options options = ParseOptions();
    if (options.configPath.empty() || options.statusPath.empty() || options.logPath.empty()) {
        return 2;
    }

    const std::wstring mutexName = MutexName(options);
    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (mutex == nullptr) {
        return 3;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    const int result = Run(options);
    AppendLog(options, "helper exited with code " + std::to_string(result));
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return result;
}
