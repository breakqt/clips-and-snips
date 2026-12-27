#include "crash_dump.h"
#include <windows.h>
#include <dbghelp.h>
#include <csignal>

#pragma comment(lib, "dbghelp.lib")

// From the C++ runtime, which has no public header for them: the exception this thread is handling.
extern "C" void** __cdecl __current_exception();
extern "C" void** __cdecl __current_exception_context();

// Filled in at startup: the handler must not need the heap.
static wchar_t logPath[MAX_PATH * 4], dumpPath[MAX_PATH * 4];
static volatile LONG crashedThread = 0;

static void logCrash(const EXCEPTION_RECORD& r) {
    HMODULE module = nullptr;
    char name[MAX_PATH] = "unknown module";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(r.ExceptionAddress), &module))
        GetModuleFileNameA(module, name, MAX_PATH);
    const char* base = name;
    for (const char* c = name; *c; ++c)
        if (*c == '\\') base = c + 1;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[512];
    // The offset still means something after a restart; the address doesn't.
    const int n = wsprintfA(line, "%04d-%02d-%02d %02d:%02d:%02d.%03d  CRASH: exception 0x%08X at 0x%p in %s+0x%IX\r\n",
                            t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, r.ExceptionCode,
                            r.ExceptionAddress, base, reinterpret_cast<UINT_PTR>(r.ExceptionAddress) - reinterpret_cast<UINT_PTR>(module));
    const HANDLE f = CreateFileW(logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written;
    WriteFile(f, line, DWORD(n), &written, nullptr);
    CloseHandle(f);
}

static LONG WINAPI onCrash(EXCEPTION_POINTERS* e) {
    const LONG self = LONG(GetCurrentThreadId());
    if (const LONG first = InterlockedCompareExchange(&crashedThread, self, 0)) {
        if (first != self) Sleep(INFINITE);  // returning would end the process before the first dump is done
        return EXCEPTION_EXECUTE_HANDLER;
    }
    logCrash(*e->ExceptionRecord);
    const HANDLE f = CreateFileW(dumpPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f, MiniDumpNormal, &info, nullptr, nullptr);
        CloseHandle(f);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

// An uncaught C++ exception on a worker thread ends in std::terminate, then abort(), and never reaches
// onCrash. std::set_terminate only covers the thread that calls it; this signal covers all of them.
static void onAbort(int) {
    signal(SIGABRT, onAbort);  // the runtime removed it, and another thread may abort during the dump
    CONTEXT here;
    RtlCaptureContext(&here);
    EXCEPTION_RECORD plain{};  // for an abort() without an exception
    plain.ExceptionCode = DWORD(STATUS_FATAL_APP_EXIT);
    plain.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
    plain.ExceptionAddress = reinterpret_cast<void*>(here.Rip);
    EXCEPTION_POINTERS e{static_cast<EXCEPTION_RECORD*>(*__current_exception()), static_cast<CONTEXT*>(*__current_exception_context())};
    if (!e.ExceptionRecord || !e.ContextRecord) e = {&plain, &here};
    onCrash(&e);
    TerminateProcess(GetCurrentProcess(), e.ExceptionRecord->ExceptionCode);
}

void installCrashDump() {
    wchar_t dir[MAX_PATH * 4 - 32];
    const DWORD n = GetModuleFileNameW(nullptr, dir, ARRAYSIZE(dir));
    if (!n || n == ARRAYSIZE(dir)) return;
    *(wcsrchr(dir, L'\\') + 1) = 0;
    wcscpy_s(logPath, dir);
    wcscat_s(logPath, L"ClipsAndSnips.log");
    wcscpy_s(dumpPath, dir);
    wcscat_s(dumpPath, L"ClipsAndSnips-crash.dmp");
    SetUnhandledExceptionFilter(onCrash);
    signal(SIGABRT, onAbort);
}
