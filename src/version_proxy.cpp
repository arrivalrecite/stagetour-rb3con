#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <atomic>

extern void ModStart(HMODULE hMod);

static std::atomic<HMODULE> g_realVersion{nullptr};

#define PROXY_LIST(X) \
    X(GetFileVersionInfoA) \
    X(GetFileVersionInfoByHandle) \
    X(GetFileVersionInfoExA) \
    X(GetFileVersionInfoExW) \
    X(GetFileVersionInfoSizeA) \
    X(GetFileVersionInfoSizeExA) \
    X(GetFileVersionInfoSizeExW) \
    X(GetFileVersionInfoSizeW) \
    X(GetFileVersionInfoW) \
    X(VerFindFileA) \
    X(VerFindFileW) \
    X(VerInstallFileA) \
    X(VerInstallFileW) \
    X(VerLanguageNameA) \
    X(VerLanguageNameW) \
    X(VerQueryValueA) \
    X(VerQueryValueW)

extern "C" {
#define DEF_PTR(name) void* p_##name = nullptr;
PROXY_LIST(DEF_PTR)
#undef DEF_PTR

void EnsureRealVersion() {
    if (g_realVersion.load(std::memory_order_acquire)) return;
    wchar_t sysDir[MAX_PATH];
    UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) return;
    wcscat(sysDir, L"\\version.dll");
    HMODULE h = LoadLibraryW(sysDir);
    if (!h) return;
#define LOAD_FN(name) p_##name = (void*)GetProcAddress(h, #name);
    PROXY_LIST(LOAD_FN)
#undef LOAD_FN
    g_realVersion.store(h, std::memory_order_release);
}
}

#define DEF_STUB(name) \
    extern "C" __attribute__((naked)) void proxy_##name() { \
        asm volatile( \
            "cmpq $0, p_" #name "(%rip)\n\t" \
            "jne 1f\n\t" \
            "pushq %rcx\n\t" \
            "pushq %rdx\n\t" \
            "pushq %r8\n\t" \
            "pushq %r9\n\t" \
            "subq $40, %rsp\n\t" \
            "call EnsureRealVersion\n\t" \
            "addq $40, %rsp\n\t" \
            "popq %r9\n\t" \
            "popq %r8\n\t" \
            "popq %rdx\n\t" \
            "popq %rcx\n\t" \
            "1:\n\t" \
            "jmp *p_" #name "(%rip)\n\t" \
        ); \
    }
PROXY_LIST(DEF_STUB)
#undef DEF_STUB

static DWORD WINAPI InitThread(LPVOID param) {
    ModStart((HMODULE)param);
    return 0;
}

static bool IsStageTourProcess() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const wchar_t* base = exe;
    for (DWORD i = 0; i < n; i++) {
        if (exe[i] == L'\\' || exe[i] == L'/') base = exe + i + 1;
    }
    return _wcsicmp(base, L"StageTour.exe") == 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        if (IsStageTourProcess()) {
            HANDLE th = CreateThread(nullptr, 0, InitThread, hModule, 0, nullptr);
            if (th) CloseHandle(th);
        }
    }
    return TRUE;
}
