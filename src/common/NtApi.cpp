#include "common/NtApi.h"

#include <mutex>

namespace nt {
namespace {
PfnNtQuerySystemInformation  g_querySystem = nullptr;
PfnNtQueryObject             g_queryObject = nullptr;
PfnNtQueryInformationProcess g_queryProc   = nullptr;
PfnNtSuspendProcess          g_suspend     = nullptr;
PfnNtResumeProcess           g_resume      = nullptr;
std::once_flag               g_once;

void ResolveOnce() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) ntdll = LoadLibraryW(L"ntdll.dll");
    if (!ntdll) return;

    g_querySystem = reinterpret_cast<PfnNtQuerySystemInformation>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQuerySystemInformation")));
    g_queryObject = reinterpret_cast<PfnNtQueryObject>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryObject")));
    g_queryProc = reinterpret_cast<PfnNtQueryInformationProcess>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtQueryInformationProcess")));
    g_suspend = reinterpret_cast<PfnNtSuspendProcess>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtSuspendProcess")));
    g_resume = reinterpret_cast<PfnNtResumeProcess>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "NtResumeProcess")));
}
}  // namespace

bool Init() {
    std::call_once(g_once, ResolveOnce);
    return g_querySystem != nullptr && g_queryObject != nullptr;
}

PfnNtQuerySystemInformation  QuerySystemInformation()  { Init(); return g_querySystem; }
PfnNtQueryObject             QueryObject()             { Init(); return g_queryObject; }
PfnNtQueryInformationProcess QueryInformationProcess() { Init(); return g_queryProc; }
PfnNtSuspendProcess          SuspendProcess()          { Init(); return g_suspend; }
PfnNtResumeProcess           ResumeProcess()           { Init(); return g_resume; }

}  // namespace nt
