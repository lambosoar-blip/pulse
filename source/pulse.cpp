// Pulse: a small activity monitor and health check for Windows 10.
// One file, plain Win32 + GDI+, no installer, no background service, no network use.
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <winsock2.h>
#include <windows.h>
#include <windowsx.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <objidl.h>
#include <algorithm>
using std::min; using std::max;
#include <gdiplus.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <dxgi.h>
#include <winevt.h>
#include <wbemidl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <poclass.h>
#include <powrprof.h>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <deque>
#include <mutex>
#include <thread>
#include <atomic>
#include <cmath>
#include <cwctype>

using std::wstring; using std::vector; using std::map;
typedef unsigned long long u64;

static const UINT WM_SNAP = WM_APP + 1, WM_HEALTH = WM_APP + 2;
static const int HIST = 60;

// ---------------------------------------------------------------- helpers
static wstring fmt(const wchar_t* f, ...) {
    wchar_t b[1024]; va_list a; va_start(a, f);
    _vsnwprintf(b, 1023, f, a); b[1023] = 0; va_end(a); return b;
}
static wstring lower(wstring s) { for (auto& c : s) c = towlower(c); return s; }
static wstring fileOf(const wstring& p) { size_t i = p.find_last_of(L"\\/"); return i == wstring::npos ? p : p.substr(i + 1); }
static wstring bytesStr(double b) {
    const wchar_t* u[] = { L"B", L"KB", L"MB", L"GB", L"TB" }; int i = 0;
    while (b >= 1000 && i < 4) { b /= 1024; i++; }
    return fmt(i < 2 || b >= 100 || (i == 2 && b >= 10) ? L"%.0f %ls" : L"%.1f %ls", b, u[i]);
}
static wstring rateStr(double b) { return b < 1024 ? wstring(L"0 KB/s") : bytesStr(b) + L"/s"; }
static wstring plural(u64 n, const wchar_t* one, const wchar_t* many) { return fmt(L"%llu %ls", n, n == 1 ? one : many); }
static wstring durStr(u64 sec) {
    u64 d = sec / 86400, h = sec / 3600 % 24, m = sec / 60 % 60;
    if (d) return plural(d, L"day", L"days") + (h ? L", " + plural(h, L"hour", L"hours") : L"");
    if (h) return plural(h, L"hour", L"hours") + (m ? fmt(L", %llu min", m) : L"");
    return fmt(L"%llu min", m);
}
static wstring joinNames(const vector<wstring>& v, size_t cap) {
    wstring s; size_t n = min(v.size(), cap);
    for (size_t i = 0; i < n; i++) { if (i) s += L", "; s += v[i]; }
    if (v.size() > cap) s += fmt(L" and %d more", (int)(v.size() - cap));
    return s;
}
static wstring regStr(HKEY root, const wchar_t* key, const wchar_t* val) {
    wchar_t b[512]; DWORD n = sizeof b;
    if (RegGetValueW(root, key, val, RRF_RT_REG_SZ, 0, b, &n)) return L"";
    wstring s = b; while (!s.empty() && s.back() == L' ') s.pop_back(); return s;
}

// ---------------------------------------------------------------- shared data
struct AppRow {
    wstring key, name; vector<DWORD> pids; bool system = false; HICON icon = 0;
    double cpu = 0, gpu = 0, io = 0; u64 mem = 0;
};
struct GpuInfo { wstring name; u64 vram = 0; double load = 0; double memUsed = 0; bool nvidia = false; };
enum { T_NONE = -1000, T_IDLE = -1001, T_STUCK = -1002, T_NOBATTERY = -1003 };
struct Snapshot {
    double cpu = 0, mem = 0, disk = 0, netDown = 0, netUp = 0, gpu = 0, diskRate = 0;
    u64 memUsed = 0, memTotal = 0; int procs = 0; double ghz = 0;
    bool diskOk = false, gpuOk = false; wstring gpuName;
    double temp[3] = { T_NONE, T_NONE, T_NONE }; // processor, graphics, battery, in Celsius or one of the codes above
    vector<GpuInfo> gpus;
    vector<AppRow> apps; bool hasApps = false;
};
struct HealthItem { int level; wstring title, text, button, action; }; // 0 good, 1 look, 2 problem, 3 info
static std::mutex g_mx;
static Snapshot g_shared;
static vector<HealthItem> g_healthShared;
static std::atomic<bool> g_quit(false), g_hidden(false), g_healthBusy(false);
static HWND g_wnd;
static HANDLE g_stop;

// ---------------------------------------------------------------- NVIDIA temperature (read from the driver already on the PC)
struct Nvml {
    HMODULE dll = 0; void* dev = 0; bool tried = false;
    int (*temp)(void*, int, unsigned*) = 0;
    int read() {
        if (!tried) {
            tried = true;
            wchar_t p[MAX_PATH]; GetSystemDirectoryW(p, MAX_PATH); wcscat(p, L"\\nvml.dll");
            dll = LoadLibraryW(p);
            if (!dll) {
                ExpandEnvironmentStringsW(L"%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll", p, MAX_PATH);
                dll = LoadLibraryW(p);
            }
            if (!dll) return -1;
            auto init = (int (*)())GetProcAddress(dll, "nvmlInit_v2");
            auto get = (int (*)(unsigned, void**))GetProcAddress(dll, "nvmlDeviceGetHandleByIndex_v2");
            temp = (int (*)(void*, int, unsigned*))GetProcAddress(dll, "nvmlDeviceGetTemperature");
            if (!init || !get || !temp || init() || get(0, &dev)) dev = 0;
        }
        unsigned t = 0;
        if (!dev || temp(dev, 0, &t)) return -1;
        return (int)t;
    }
};

// ---------------------------------------------------------------- processor temperature
// Windows shares the motherboard's own heat sensors without special rights. Exact per-core readings would need a
// kernel driver, and Microsoft Defender blocks the usual one, so Pulse leaves that alone.
struct Zones {
    struct Z { double lo, hi; }; map<wstring, Z> seen; int samples = 0; double cpuLo = 100, cpuHi = 0;
    double pick(const vector<std::pair<wstring, double>>& celsius, double cpu) {
        samples++; cpuLo = min(cpuLo, cpu); cpuHi = max(cpuHi, cpu); double best = T_NONE, bestCpu = T_NONE; bool stuck = false;
        for (auto& z : celsius) {
            if (z.second < 5 || z.second > 115) continue; // placeholder values
            auto& k = seen.emplace(z.first, Z{ z.second, z.second }).first->second; k.lo = min(k.lo, z.second); k.hi = max(k.hi, z.second);
            // Some PCs report one number forever. After three minutes and a real change in workload, stop believing it.
            if (samples > 180 && cpuHi - cpuLo > 40 && k.hi - k.lo < 0.2) { stuck = true; continue; }
            best = max(best, z.second); if (z.first.find(L"cpu") != wstring::npos) bestCpu = max(bestCpu, z.second);
        }
        return bestCpu > T_NONE ? bestCpu : best > T_NONE ? best : stuck ? T_STUCK : T_NONE;
    }
};

// ---------------------------------------------------------------- battery
static const GUID BATTERY_CLASS = { 0x72631e54, 0x78A4, 0x11d0, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a } };
struct BatteryFacts { bool present = false; int health = -1; double temp = T_NONE; }; // health: full charge now, as a percentage of when new
static BatteryFacts readBattery() {
    BatteryFacts r; HDEVINFO di = SetupDiGetClassDevsW(&BATTERY_CLASS, 0, 0, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return r;
    SP_DEVICE_INTERFACE_DATA id = { sizeof id };
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, 0, &BATTERY_CLASS, i, &id); i++) {
        DWORD n = 0; SetupDiGetDeviceInterfaceDetailW(di, &id, 0, 0, &n, 0); if (!n) continue;
        vector<BYTE> b(n); auto* d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)b.data(); d->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &id, d, n, &n, 0)) continue;
        HANDLE h = CreateFileW(d->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        BATTERY_QUERY_INFORMATION bq = {}; DWORD w = 0, got;
        if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_TAG, &w, sizeof w, &bq.BatteryTag, sizeof bq.BatteryTag, &got, 0) && bq.BatteryTag) {
            BATTERY_INFORMATION bi = {}; bq.InformationLevel = BatteryInformation;
            if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &bq, sizeof bq, &bi, sizeof bi, &got, 0) && (bi.Capabilities & BATTERY_SYSTEM_BATTERY)) {
                r.present = true;
                if (bi.DesignedCapacity && bi.DesignedCapacity != 0xFFFFFFFF && bi.FullChargedCapacity != 0xFFFFFFFF)
                    r.health = max(r.health, (int)min(100.0, 100.0 * bi.FullChargedCapacity / bi.DesignedCapacity));
                ULONG k = 0; bq.InformationLevel = BatteryTemperature; // tenths of a degree Kelvin; many laptops don't support it
                if (DeviceIoControl(h, IOCTL_BATTERY_QUERY_INFORMATION, &bq, sizeof bq, &k, sizeof k, &got, 0) && got == sizeof k) {
                    double c = k / 10.0 - 273.15; if (c > -20 && c < 100 && c != 0) r.temp = max(r.temp, c);
                }
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(di); return r;
}

// ---------------------------------------------------------------- process list
struct UStr { USHORT len, max; PWSTR buf; };
struct SysProc {
    ULONG next, threads; LARGE_INTEGER wsPrivate; ULONG hardFaults, threadsHigh; ULONGLONG cycles;
    LARGE_INTEGER created, user, kernel; UStr image; LONG prio; HANDLE pid, parent; ULONG handles, session;
    ULONG_PTR key; SIZE_T peakVirt, virt; ULONG faults; SIZE_T peakWs, ws, qpp, qp, qpn, qn, pagefile, peakPagefile, priv;
    LARGE_INTEGER readOps, writeOps, otherOps, readBytes, writeBytes, otherBytes;
};
typedef LONG(NTAPI* NtQSI)(int, void*, ULONG, ULONG*);

struct ExeInfo { wstring name; HICON icon = 0; bool system = false; };
static ExeInfo describeExe(const wstring& path) {
    ExeInfo e; e.name = fileOf(path);
    wchar_t win[MAX_PATH]; GetWindowsDirectoryW(win, MAX_PATH);
    wstring w = lower(win) + L"\\"; e.system = lower(path).compare(0, w.size(), w) == 0;
    DWORD h, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (n) {
        vector<BYTE> b(n); struct { WORD lang, cp; } * tr; UINT tn = 0; wchar_t* s; UINT sn = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, n, b.data()) &&
            VerQueryValueW(b.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &tn) && tn >= 4) {
            wstring q = fmt(L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
            if (VerQueryValueW(b.data(), q.c_str(), (void**)&s, &sn) && sn > 1 && s[0] && s[0] != L' ')
                e.name = wstring(s, wcsnlen(s, sn));
        }
    }
    if (lower(fileOf(path)) == L"svchost.exe") e.name = L"Windows background services";
    SHFILEINFOW fi = {};
    if (SHGetFileInfoW(path.c_str(), 0, &fi, sizeof fi, SHGFI_ICON | SHGFI_SMALLICON)) e.icon = fi.hIcon;
    return e;
}
static wstring pathOf(DWORD pid) {
    wstring r; HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (h) { wchar_t b[1024]; DWORD n = 1024; if (QueryFullProcessImageNameW(h, 0, b, &n)) r.assign(b, n); CloseHandle(h); }
    return r;
}

struct Sampler {
    struct Seen { u64 cpu, io, created; wstring path; };
    map<DWORD, Seen> seen; map<wstring, ExeInfo> exes; vector<BYTE> buf;
    u64 lastTick = 0; int cpus = 1; NtQSI query = 0;
    u64 idle0 = 0, busy0 = 0;
    PDH_HQUERY q = 0; PDH_HCOUNTER cIdle = 0, cBytes = 0, cGpu = 0, cGpuMem = 0, cPerf = 0, cFreq = 0, cZoneFine = 0, cZone = 0;
    map<wstring, GpuInfo> adapters; Nvml nv; Zones zones; int tempAge = 99, batAge = 99; double gpuT = T_NONE, batT = T_NONE;
    u64 in0 = 0, out0 = 0, net0 = 0; size_t nets0 = 0;

    void init() {
        cpus = max(1, (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
        query = (NtQSI)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
        buf.resize(1 << 20);
        if (!PdhOpenQueryW(0, 0, &q)) {
            auto add = [&](const wchar_t* p) { PDH_HCOUNTER c = 0; return PdhAddEnglishCounterW(q, p, 0, &c) ? (PDH_HCOUNTER)0 : c; };
            cIdle = add(L"\\PhysicalDisk(*)\\% Idle Time");
            cBytes = add(L"\\PhysicalDisk(_Total)\\Disk Bytes/sec");
            cGpu = add(L"\\GPU Engine(*)\\Utilization Percentage");
            cGpuMem = add(L"\\GPU Adapter Memory(*)\\Dedicated Usage");
            cFreq = add(L"\\Processor Information(_Total)\\Processor Frequency");
            cPerf = add(L"\\Processor Information(_Total)\\% Processor Performance");
            cZoneFine = add(L"\\Thermal Zone Information(*)\\High Precision Temperature");
            cZone = add(L"\\Thermal Zone Information(*)\\Temperature");
            PdhCollectQueryData(q);
        }
        IDXGIFactory1* f = 0;
        if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) {
            IDXGIAdapter1* a;
            for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
                DXGI_ADAPTER_DESC1 d; 
                if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                    GpuInfo g; g.name = d.Description; g.vram = d.DedicatedVideoMemory; g.nvidia = d.VendorId == 0x10DE;
                    for (const wchar_t* junk : { L"NVIDIA ", L"(R)", L"(TM)" }) {
                        size_t p; while ((p = g.name.find(junk)) != wstring::npos) g.name.erase(p, wcslen(junk));
                    }
                    adapters[lower(fmt(L"luid_0x%08X_0x%08X", (unsigned)d.AdapterLuid.HighPart, (unsigned)d.AdapterLuid.LowPart))] = g;
                }
                a->Release();
            }
            f->Release();
        }
    }
    vector<std::pair<wstring, double>> arr(PDH_HCOUNTER c) {
        vector<std::pair<wstring, double>> r; if (!c) return r;
        DWORD sz = 0, n = 0; DWORD fl = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
        if (PdhGetFormattedCounterArrayW(c, fl, &sz, &n, 0) != (PDH_STATUS)PDH_MORE_DATA) return r;
        vector<BYTE> b(sz + 4096); sz = (DWORD)b.size(); auto* it = (PDH_FMT_COUNTERVALUE_ITEM_W*)b.data();
        if (PdhGetFormattedCounterArrayW(c, fl, &sz, &n, it)) return r;
        for (DWORD i = 0; i < n; i++)
            if (it[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || it[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
                r.push_back({ lower(it[i].szName), it[i].FmtValue.doubleValue });
        return r;
    }
    double one(PDH_HCOUNTER c) {
        PDH_FMT_COUNTERVALUE v; if (!c || PdhGetFormattedCounterValue(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, 0, &v)) return 0;
        return v.doubleValue;
    }
    void sample(Snapshot& s, bool withApps) {
        FILETIME fi, fk, fu; GetSystemTimes(&fi, &fk, &fu);
        auto v = [](FILETIME f) { return ((u64)f.dwHighDateTime << 32) | f.dwLowDateTime; };
        u64 idle = v(fi), all = v(fk) + v(fu);
        if (busy0 && all > busy0) s.cpu = std::clamp(100.0 * (1.0 - (double)(idle - idle0) / (all - busy0)), 0.0, 100.0);
        idle0 = idle; busy0 = all;

        MEMORYSTATUSEX m = { sizeof m }; GlobalMemoryStatusEx(&m);
        s.memTotal = m.ullTotalPhys; s.memUsed = m.ullTotalPhys - m.ullAvailPhys; s.mem = 100.0 * s.memUsed / max<u64>(1, s.memTotal);

        map<DWORD, double> gpuPid;
        if (q && !PdhCollectQueryData(q)) {
            for (auto& p : arr(cIdle)) if (p.first != L"_total") { s.diskOk = true; s.disk = max(s.disk, std::clamp(100 - p.second, 0.0, 100.0)); }
            s.diskRate = one(cBytes); s.ghz = one(cFreq) * one(cPerf) / 100000.0;
            vector<std::pair<wstring, double>> z; for (auto& p : arr(cZoneFine)) z.push_back({ p.first, p.second / 10 - 273.15 });
            if (z.empty()) for (auto& p : arr(cZone)) z.push_back({ p.first, p.second - 273.15 });
            s.temp[0] = zones.pick(z, s.cpu);
            // Instances look like pid_1234_luid_0x00000000_0x0000ABCD_phys_0_eng_0_engtype_3D.
            // Like Task Manager, a graphics chip is as busy as its busiest engine.
            map<wstring, double> engine; map<DWORD, map<wstring, double>> perPid;
            auto g = arr(cGpu); s.gpuOk = !g.empty();
            for (auto& p : g) {
                size_t l = p.first.find(L"luid_"), e = p.first.find(L"_engtype"); if (l == wstring::npos) continue;
                wstring en = p.first.substr(l, e == wstring::npos ? e : e - l);
                engine[en] += p.second;
                if (p.second > 0) perPid[(DWORD)_wtoi(p.first.c_str() + 4)][en] += p.second;
            }
            for (auto& pp : perPid) for (auto& e : pp.second) gpuPid[pp.first] = max(gpuPid[pp.first], e.second);
            for (auto& a : adapters) a.second.load = a.second.memUsed = 0;
            for (auto& e : engine) {
                double u = min(100.0, e.second); s.gpu = max(s.gpu, u);
                auto a = adapters.find(e.first.substr(0, 26)); if (a != adapters.end()) a->second.load = max(a->second.load, u);
            }
            for (auto& p : arr(cGpuMem)) { auto a = adapters.find(p.first.substr(0, 26)); if (a != adapters.end()) a->second.memUsed += p.second; }
        }
        bool nvThere = false, nvBusy = false; double best = -1;
        for (auto& a : adapters) {
            s.gpus.push_back(a.second);
            if (a.second.load > best) { best = a.second.load; s.gpuName = a.second.name; }
            if (a.second.nvidia) { nvThere = true; nvBusy = nvBusy || a.second.load >= 1; }
        }
        // On laptops with two graphics chips, asking an idle NVIDIA one for its temperature wakes it up and costs battery,
        // so only ask while it is working.
        if (!nvThere) gpuT = T_NONE;
        else if (!nvBusy && adapters.size() > 1) { gpuT = T_IDLE; tempAge = 99; }
        else if (++tempAge >= 3) { int t = nv.read(); gpuT = t > 0 ? t : T_NONE; tempAge = 0; }
        s.temp[1] = gpuT;
        if (++batAge >= 10) { BatteryFacts b = readBattery(); batT = b.present ? b.temp : T_NOBATTERY; batAge = 0; }
        s.temp[2] = batT;

        MIB_IF_TABLE2* t = 0; u64 in = 0, out = 0; size_t nets = 0;
        if (!GetIfTable2(&t)) {
            for (ULONG i = 0; i < t->NumEntries; i++) {
                auto& r = t->Table[i];
                if (r.InterfaceAndOperStatusFlags.HardwareInterface && !r.InterfaceAndOperStatusFlags.FilterInterface &&
                    r.OperStatus == IfOperStatusUp && r.Type != IF_TYPE_SOFTWARE_LOOPBACK) { in += r.InOctets; out += r.OutOctets; nets++; }
            }
            FreeMibTable(t);
        }
        u64 now = GetTickCount64();
        if (net0 && now > net0 && nets == nets0 && in >= in0 && out >= out0) {
            s.netDown = (in - in0) * 1000.0 / (now - net0); s.netUp = (out - out0) * 1000.0 / (now - net0);
        }
        in0 = in; out0 = out; net0 = now; nets0 = nets;
        if (withApps) apps(s, gpuPid);
    }
    void apps(Snapshot& s, map<DWORD, double>& gpuPid) {
        ULONG need = 0; LONG st = -1;
        for (int i = 0; i < 4 && query; i++) {
            st = query(5, buf.data(), (ULONG)buf.size(), &need);
            if (st != (LONG)0xC0000004) break;
            buf.resize(max<size_t>(need + 65536, buf.size() * 2));
        }
        if (st) return;
        u64 now = GetTickCount64(); double dt = lastTick ? (now - lastTick) / 1000.0 : 0; lastTick = now;
        map<DWORD, Seen> next; map<wstring, AppRow> rows;
        for (BYTE* p = buf.data();;) {
            auto* sp = (SysProc*)p; DWORD pid = (DWORD)(ULONG_PTR)sp->pid;
            if (pid) {
                s.procs++;
                Seen n = { (u64)(sp->user.QuadPart + sp->kernel.QuadPart), (u64)(sp->readBytes.QuadPart + sp->writeBytes.QuadPart), (u64)sp->created.QuadPart, L"" };
                auto o = seen.find(pid); bool same = o != seen.end() && o->second.created == n.created;
                n.path = same ? o->second.path : pathOf(pid);
                wstring image = sp->image.buf ? wstring(sp->image.buf, sp->image.len / 2) : L"System";
                wstring key = lower(n.path.empty() ? image : n.path);
                auto& r = rows[key];
                if (r.pids.empty()) {
                    r.key = key;
                    if (n.path.empty()) {
                        r.name = image; r.system = true; // Windows keeps the path private for its own protected processes.
                        if (image == L"MsMpEng.exe") r.name = L"Microsoft Defender antivirus";
                        if (image == L"System") r.name = L"Windows core";
                        if (image == L"Registry") r.name = L"Windows registry";
                        if (image == L"Memory Compression") r.name = L"Windows memory compression";
                    } else {
                        auto e = exes.find(key); if (e == exes.end()) e = exes.emplace(key, describeExe(n.path)).first;
                        r.name = e->second.name; r.system = e->second.system; r.icon = e->second.icon;
                    }
                }
                r.pids.push_back(pid);
                r.mem += sp->wsPrivate.QuadPart ? sp->wsPrivate.QuadPart : sp->ws;
                if (same && dt > 0) {
                    if (n.cpu >= o->second.cpu) r.cpu += (n.cpu - o->second.cpu) / 1e7 / dt / cpus * 100;
                    if (n.io >= o->second.io) r.io += (n.io - o->second.io) / dt;
                }
                auto g = gpuPid.find(pid); if (g != gpuPid.end()) r.gpu += g->second;
                next[pid] = n;
            }
            if (!sp->next) break; p += sp->next;
        }
        seen.swap(next);
        for (auto& r : rows) { r.second.cpu = min(100.0, r.second.cpu); r.second.gpu = min(100.0, r.second.gpu); s.apps.push_back(r.second); }
        s.hasApps = true;
    }
};

static void samplerThread() {
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    static Sampler sm; sm.init(); Snapshot first; sm.sample(first, true);
    // Fetching icons gives this thread hidden windows, so it must keep answering messages while it waits;
    // otherwise other programs can stall when they close or talk to every window.
    u64 due = GetTickCount64() + 400;
    for (;;) {
        u64 t = GetTickCount64();
        if (t < due) {
            DWORD r = MsgWaitForMultipleObjects(1, &g_stop, FALSE, (DWORD)(due - t), QS_ALLINPUT);
            if (r == WAIT_OBJECT_0) return;
            MSG m; while (PeekMessageW(&m, 0, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }
            continue;
        }
        if (WaitForSingleObject(g_stop, 0) == WAIT_OBJECT_0) return;
        due = t + 1000; Snapshot s; sm.sample(s, !g_hidden);
        { std::lock_guard<std::mutex> l(g_mx); g_shared = s; }
        PostMessageW(g_wnd, WM_SNAP, 0, 0);
    }
}

// ---------------------------------------------------------------- health check
static const wchar_t* PART[] = { L"Processor", L"Graphics", L"Battery" };
static int heat(int part, double c) { return c < (part == 2 ? 40 : 80) ? 0 : c < (part == 2 ? 50 : 90) ? 1 : 2; } // normal, warm, hot
static vector<vector<wstring>> wmi(const wchar_t* ns, const wchar_t* query, vector<const wchar_t*> cols, bool* ok) {
    vector<vector<wstring>> out; *ok = false; IWbemLocator* loc = 0; IWbemServices* svc = 0; IEnumWbemClassObject* en = 0;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, 0, CLSCTX_INPROC_SERVER, IID_IWbemLocator, (void**)&loc))) return out;
    BSTR n = SysAllocString(ns), l = SysAllocString(L"WQL"), qs = SysAllocString(query);
    if (SUCCEEDED(loc->ConnectServer(n, 0, 0, 0, WBEM_FLAG_CONNECT_USE_MAX_WAIT, 0, 0, &svc))) {
        CoSetProxyBlanket(svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, 0, RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, 0, EOAC_NONE);
        if (SUCCEEDED(svc->ExecQuery(l, qs, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, 0, &en))) {
            IWbemClassObject* o; ULONG got; HRESULT hr;
            while ((hr = en->Next(15000, 1, &o, &got)) == S_OK && got) {
                vector<wstring> row;
                for (auto c : cols) {
                    VARIANT v; VariantInit(&v); wstring s;
                    if (SUCCEEDED(o->Get(c, 0, &v, 0, 0)) && v.vt != VT_NULL && SUCCEEDED(VariantChangeType(&v, &v, 0, VT_BSTR))) s = v.bstrVal;
                    VariantClear(&v); row.push_back(s);
                }
                out.push_back(row); o->Release();
            }
            *ok = hr == WBEM_S_FALSE; en->Release();
        }
        svc->Release();
    }
    SysFreeString(n); SysFreeString(l); SysFreeString(qs); loc->Release(); return out;
}

// Counts matching events of the last two weeks; optionally tallies the first data field (the crashing program's name).
static int events(const wchar_t* log, const wstring& cond, map<wstring, int>* names = 0) {
    wstring q = L"*[System[" + cond + L" and TimeCreated[timediff(@SystemTime) <= 1209600000]]]";
    EVT_HANDLE h = EvtQuery(0, log, q.c_str(), EvtQueryChannelPath | EvtQueryReverseDirection); if (!h) return -1;
    int n = 0; EVT_HANDLE ev[32]; DWORD got;
    while (n < 2000 && EvtNext(h, 32, ev, 3000, 0, &got)) for (DWORD i = 0; i < got; i++) {
        n++;
        if (names) {
            DWORD need = 0, props; EvtRender(0, ev[i], EvtRenderEventXml, 0, 0, &need, &props);
            vector<wchar_t> b(need / 2 + 2);
            if (need && EvtRender(0, ev[i], EvtRenderEventXml, need, b.data(), &need, &props)) {
                wstring x = b.data(); size_t d = x.find(L"<Data"), a = x.find(L'>', d), z = x.find(L"</Data>", d);
                if (d != wstring::npos && a != wstring::npos && z != wstring::npos && z > a) (*names)[x.substr(a + 1, z - a - 1)]++;
            }
        }
        EvtClose(ev[i]);
    }
    DWORD err = GetLastError(); EvtClose(h);
    return n == 0 && err != ERROR_NO_MORE_ITEMS ? -1 : n;
}

static vector<wstring> badDevices() {
    vector<wstring> r; HDEVINFO di = SetupDiGetClassDevsW(0, 0, 0, DIGCF_PRESENT | DIGCF_ALLCLASSES);
    if (di == INVALID_HANDLE_VALUE) return r;
    SP_DEVINFO_DATA d = { sizeof d };
    for (DWORD i = 0; SetupDiEnumDeviceInfo(di, i, &d); i++) {
        ULONG st = 0, prob = 0;
        if (CM_Get_DevNode_Status(&st, &prob, d.DevInst, 0) != CR_SUCCESS || !(st & DN_HAS_PROBLEM) || prob == CM_PROB_DISABLED) continue;
        wchar_t n[256] = L"";
        if (!SetupDiGetDeviceRegistryPropertyW(di, &d, SPDRP_FRIENDLYNAME, 0, (BYTE*)n, sizeof n - 2, 0) &&
            !SetupDiGetDeviceRegistryPropertyW(di, &d, SPDRP_DEVICEDESC, 0, (BYTE*)n, sizeof n - 2, 0)) wcscpy(n, L"Unknown device");
        r.push_back(n);
    }
    SetupDiDestroyDeviceInfoList(di); return r;
}

static vector<wstring> startupApps() {
    std::set<wstring> r;
    auto off = [](HKEY root, const wchar_t* list, const wchar_t* name) {
        BYTE b[64]; DWORD n = sizeof b; wstring k = wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\") + list;
        return !RegGetValueW(root, k.c_str(), name, RRF_RT_REG_BINARY, 0, b, &n) && n && (b[0] & 1);
    };
    struct { HKEY root; const wchar_t* key; const wchar_t* list; } keys[] = {
        { HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"Run" },
        { HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"Run" },
        { HKEY_LOCAL_MACHINE, L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run", L"Run32" } };
    for (auto& k : keys) {
        HKEY h; if (RegOpenKeyExW(k.root, k.key, 0, KEY_READ, &h)) continue;
        wchar_t n[512]; DWORD c = 512;
        for (DWORD i = 0; !RegEnumValueW(h, i, n, &c, 0, 0, 0, 0); i++, c = 512) if (n[0] && !off(k.root, k.list, n)) r.insert(n);
        RegCloseKey(h);
    }
    struct { int id; HKEY root; } dirs[] = { { CSIDL_STARTUP, HKEY_CURRENT_USER }, { CSIDL_COMMON_STARTUP, HKEY_LOCAL_MACHINE } };
    for (auto& d : dirs) {
        wchar_t p[MAX_PATH]; if (FAILED(SHGetFolderPathW(0, d.id, 0, 0, p))) continue;
        WIN32_FIND_DATAW f; HANDLE h = FindFirstFileW((wstring(p) + L"\\*").c_str(), &f); if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wstring n = f.cFileName;
            if ((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || lower(n) == L"desktop.ini" || off(d.root, L"StartupFolder", n.c_str())) continue;
            r.insert(n.substr(0, n.find_last_of(L'.')));
        } while (FindNextFileW(h, &f));
        FindClose(h);
    }
    return vector<wstring>(r.begin(), r.end());
}

struct Peaks { double v[3]; };
static void healthThread(Snapshot now, double cpuAvg, Peaks peak) {
    CoInitializeEx(0, COINIT_MULTITHREADED);
    CoInitializeSecurity(0, -1, 0, 0, RPC_C_AUTHN_LEVEL_DEFAULT, RPC_C_IMP_LEVEL_IMPERSONATE, 0, EOAC_NONE, 0);
    vector<HealthItem> v; auto add = [&](int l, wstring t, wstring x, wstring b = L"", wstring a = L"") { v.push_back({ l, t, x, b, a }); };
    const wchar_t* unread = L"Windows didn't share this information, so it couldn't be checked.";

    // Drives: condition
    bool ok; auto disks = wmi(L"root\\Microsoft\\Windows\\Storage", L"SELECT FriendlyName,HealthStatus,MediaType FROM MSFT_PhysicalDisk", { L"FriendlyName", L"HealthStatus", L"MediaType" }, &ok);
    int diskErr = events(L"System", L"Provider[@Name='disk'] and (EventID=7 or EventID=11 or EventID=51 or EventID=52)");
    if (disks.empty()) add(3, L"Drive condition", unread);
    for (auto& d : disks) {
        wstring kind = d[2] == L"4" ? L"solid-state drive" : d[2] == L"3" ? L"mechanical hard drive" : L"drive", who = d[0] + L" (" + kind + L")";
        if (d[1] == L"2") add(2, L"Drive condition", who + L" reports that it is failing. Back up your files now, before anything else.");
        else if (d[1] == L"1") add(1, L"Drive condition", who + L" reports early signs of trouble. Back up your files soon.");
        else if (d[1] == L"0") add(0, L"Drive condition", who + L" reports that it is healthy." + (d[2] == L"3" ? L" Mechanical drives are slow by nature, so swapping it for a solid-state one would speed up the whole PC." : L""));
        else add(3, L"Drive condition", who + L" doesn't report its condition.");
    }
    if (diskErr > 0) add(2, L"Drive errors", L"Windows logged " + plural(diskErr, L"read or write error", L"read or write errors") + L" on a drive in the last two weeks. It could be an external drive or a loose cable, but back up your files to be safe.");

    // Drives: space
    wchar_t dr[256]; GetLogicalDriveStringsW(255, dr);
    for (wchar_t* p = dr; *p; p += wcslen(p) + 1) {
        ULARGE_INTEGER fr, tot; if (GetDriveTypeW(p) != DRIVE_FIXED || !GetDiskFreeSpaceExW(p, &fr, &tot, 0) || !tot.QuadPart) continue;
        double pc = 100.0 * fr.QuadPart / tot.QuadPart; int l = pc < 5 ? 2 : pc < 12 ? 1 : 0;
        add(l, fmt(L"Space on drive %c", p[0]), bytesStr((double)fr.QuadPart) + L" free of " + bytesStr((double)tot.QuadPart) +
            (l == 2 ? L". That's nearly full, which slows Windows down and can block updates." : l ? L". It's getting tight." : L"."), l ? L"Free up space" : L"", L"ms-settings:storagesense");
    }

    // Memory and processor
    auto top = now.apps; std::sort(top.begin(), top.end(), [](const AppRow& a, const AppRow& b) { return a.mem > b.mem; });
    vector<wstring> names; for (size_t i = 0; i < top.size() && names.size() < 3; i++) if (!top[i].system) names.push_back(top[i].name + L" (" + bytesStr((double)top[i].mem) + L")");
    int ml = now.mem > 92 ? 2 : now.mem > 82 ? 1 : 0;
    add(ml, L"Memory", bytesStr((double)now.memUsed) + L" of " + bytesStr((double)now.memTotal) + L" in use" + (ml ? L", which is enough to make things sluggish" : L"") + L"." + (names.empty() ? L"" : L" Biggest users: " + joinNames(names, 3) + L"."));
    auto topc = now.apps; std::sort(topc.begin(), topc.end(), [](const AppRow& a, const AppRow& b) { return a.cpu > b.cpu; });
    add(cpuAvg > 80 ? 1 : 0, L"Processor", fmt(L"%.0f%% busy on average over the last minute.", cpuAvg) + (cpuAvg > 80 && !topc.empty() ? L" The busiest right now is " + topc[0].name + L"." : L""));
    SYSTEM_POWER_STATUS ps = {}; GetSystemPowerStatus(&ps);
    {
        SYSTEM_INFO si; GetSystemInfo(&si); struct PPI { ULONG n, maxMhz, cur, limit, a, b; }; vector<PPI> pi(si.dwNumberOfProcessors);
        if (!CallNtPowerInformation(ProcessorInformation, 0, 0, pi.data(), (ULONG)(pi.size() * sizeof(PPI))) && pi[0].maxMhz && pi[0].limit < pi[0].maxMhz * 0.85)
            add(1, L"Processor speed", fmt(L"Windows is holding the processor to %.0f%% of its normal speed. ", 100.0 * pi[0].limit / pi[0].maxMhz) + (ps.ACLineStatus == 0 ? L"That's common on battery power." : L"The usual causes are heat, dust in the fan, or a power-saving plan."), L"Power settings", L"ms-settings:powersleep");
    }

    int hot = 0; wstring temps; bool any = false;
    for (int i = 0; i < 3; i++) if (peak.v[i] > T_NONE) {
        any = true; hot = max(hot, heat(i, peak.v[i])); if (!temps.empty()) temps += L", ";
        temps += wstring(PART[i]) + fmt(L" %.0f\x00B0" L"C", peak.v[i]);
    }
    if (!any) add(3, L"Temperature", L"This PC doesn't share its temperatures with Windows.");
    else add(hot, L"Temperature", L"Highest since Pulse opened: " + temps + L"." + (hot == 2 ? L" That's too hot. Check that the vents are clear and the fan is spinning." : hot ? L" That's on the warm side. Clearing dust from the vents usually helps." : L""));

    // Battery
    BatteryFacts bat = readBattery(); int bh = bat.health;
    if (bh > 0) { int l = bh < 40 ? 2 : bh < 65 ? 1 : 0; add(l, L"Battery wear", fmt(L"A full charge now holds about %d%% of what it did when new.", bh) + (l == 2 ? L" It's worn out and worth replacing." : l ? L" Expect noticeably shorter battery life." : L"")); }
    else if (ps.BatteryFlag != 255 && !(ps.BatteryFlag & 128)) add(3, L"Battery wear", L"This battery doesn't report its wear.");

    // Stability
    int cut = events(L"System", L"Provider[@Name='Microsoft-Windows-Kernel-Power'] and (EventID=41)");
    int blue = events(L"System", L"Provider[@Name='Microsoft-Windows-WER-SystemErrorReporting'] and (EventID=1001)");
    if (cut < 0) add(3, L"Sudden shutdowns", unread);
    else if (!cut) add(0, L"Sudden shutdowns", L"None in the last two weeks.");
    else add(cut > 2 || blue > 0 ? 2 : 1, L"Sudden shutdowns", L"The PC stopped without shutting down properly " + plural(cut, L"time", L"times") + L" in the last two weeks" + (blue > 0 ? L", including " + plural(blue, L"blue screen", L"blue screens") : L"") + L". Holding the power button or a flat battery also counts.", L"See history", L"perfmon /rel");
    int gfx = events(L"System", L"Provider[@Name='Display'] and (EventID=4101)");
    if (gfx > 0) add(1, L"Graphics driver", L"The graphics driver froze and recovered " + plural(gfx, L"time", L"times") + L" in the last two weeks. Updating the driver usually fixes this.");
    map<wstring, int> crash; int cr = events(L"Application", L"Provider[@Name='Application Error'] and (EventID=1000)", &crash);
    if (cr < 0) add(3, L"App crashes", unread);
    else if (!cr) add(0, L"App crashes", L"None in the last two weeks.");
    else {
        vector<std::pair<int, wstring>> c; for (auto& k : crash) c.push_back({ k.second, k.first }); std::sort(c.rbegin(), c.rend());
        add(cr >= 5 ? 1 : 0, L"App crashes", plural(cr, L"crash", L"crashes") + L" in the last two weeks." + (c.empty() ? L"" : fmt(L" Most often: %ls (%d).", c[0].second.c_str(), c[0].first)), cr >= 5 ? L"See history" : L"", L"perfmon /rel");
    }

    // Devices, startup, security, restart
    auto bad = badDevices();
    add(bad.empty() ? 0 : 1, L"Devices and drivers", bad.empty() ? L"Every connected device is working." : L"Not working properly: " + joinNames(bad, 4) + L".", bad.empty() ? L"" : L"Open devices", L"devmgmt.msc");
    auto st = startupApps();
    add(st.size() > 8 ? 1 : 0, L"Apps that start with Windows", st.empty() ? wstring(L"None.") : plural(st.size(), L"app", L"apps") + L": " + joinNames(st, 6) + L"." + (st.size() > 8 ? L" Switching some off makes the PC start faster." : L""), st.empty() ? L"" : L"Choose apps", L"ms-settings:startupapps");
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    HMODULE wsc = LoadLibraryW((wstring(sys) + L"\\wscapi.dll").c_str());
    auto wh = wsc ? (HRESULT(WINAPI*)(DWORD, int*))GetProcAddress(wsc, "WscGetSecurityProviderHealth") : 0;
    int av = -1, fw = -1; if (wh) { if (wh(4, &av) != S_OK) av = -1; if (wh(1, &fw) != S_OK) fw = -1; }
    if (av < 0) add(3, L"Antivirus and firewall", unread);
    else {
        bool a = av == 0, f = fw == 0 || fw < 0;
        add(a && f ? 0 : 2, L"Antivirus and firewall", a && f ? (fw < 0 ? L"The antivirus is on." : L"Both are on.") : !a && !f ? L"Neither the antivirus nor the firewall is fully on." : !a ? L"The antivirus is off or out of date." : L"The firewall is off.", a && f ? L"" : L"Open security", L"windowsdefender:");
    }
    HKEY rk; bool pend = !RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\WindowsUpdate\\Auto Update\\RebootRequired", 0, KEY_READ | KEY_WOW64_64KEY, &rk);
    if (pend) RegCloseKey(rk);
    u64 up = GetTickCount64() / 1000; bool old = up > 7 * 86400;
    add(pend || old ? 1 : 0, L"Last restart", L"Running for " + durStr(up) + L"." + (pend ? L" An update is waiting for a restart." : old ? L" A restart clears out leftovers. Choose Restart, because Shut down doesn't fully reset Windows 10." : L""));

    std::stable_sort(v.begin(), v.end(), [](const HealthItem& a, const HealthItem& b) { int o[] = { 2, 1, 0, 3 }; return o[a.level] < o[b.level]; });
    { std::lock_guard<std::mutex> l(g_mx); g_healthShared = v; }
    g_healthBusy = false; PostMessageW(g_wnd, WM_HEALTH, 0, 0); CoUninitialize();
}

// ---------------------------------------------------------------- interface
struct Theme { COLORREF bg, card, line, text, sub, hover, accent, btn; };
static const Theme LIGHT = { 0xF4F5F5, 0xFFFFFF, 0xE4E5E5, 0x191919, 0x666666, 0xF6F4F2, 0xE07D25, 0xECEDED };
static const Theme DARK = { 0x101010, 0x191919, 0x2E2E2E, 0xEFEFEF, 0x9C9C9C, 0x262422, 0xED8C33, 0x2B2B2B };
static Theme T; static bool g_dark;
static double S = 1; static int px(double v) { return (int)std::lround(v * S); }
static HFONT fSmall, fBody, fBold, fBig, fTitle;

static int tab = 0, sortCol = 1, scrollY = 0, contentH = 0; static bool sortDesc = true;
static Snapshot cur; static vector<AppRow> rows; static wstring selKey;
static std::deque<double> hist[5]; static double peak[3] = { T_NONE, T_NONE, T_NONE }; static vector<HealthItem> health; static bool healthRan = false; static wstring note;
static POINT mouse = { -1, -1 }; static bool tracking = false; static int wheelAcc = 0; static int dragOff = -1;
struct Hit { RECT r; int id; }; static vector<Hit> hits; static int pressed = 0;
enum { H_TAB = 1, H_COL = 10, H_CLOSE = 20, H_RECHECK, H_REPORT, H_THUMB, H_ROW = 100, H_ACT = 10000 };
static RECT listR, thumbR;

static Gdiplus::Color gc(COLORREF c, int a = 255) { return Gdiplus::Color((BYTE)a, GetRValue(c), GetGValue(c), GetBValue(c)); }
static bool in(const RECT& r, POINT p) { return PtInRect(&r, p); }
static int hitAt(POINT p) { for (size_t i = hits.size(); i-- > 0;) if (in(hits[i].r, p)) return hits[i].id; return 0; }

static void loadTheme() {
    DWORD v = 1, n = sizeof v;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, 0, &v, &n);
    g_dark = !v; T = g_dark ? DARK : LIGHT;
    HMODULE d = LoadLibraryW(L"dwmapi.dll"); auto f = d ? (HRESULT(WINAPI*)(HWND, DWORD, const void*, DWORD))GetProcAddress(d, "DwmSetWindowAttribute") : 0;
    BOOL b = g_dark; if (f && FAILED(f(g_wnd, 20, &b, sizeof b))) f(g_wnd, 19, &b, sizeof b);
    if (d) FreeLibrary(d);
}
static void loadFonts() {
    for (HFONT* f : { &fSmall, &fBody, &fBold, &fBig, &fTitle }) if (*f) DeleteObject(*f);
    auto mk = [](double sz, int w, const wchar_t* n) { return CreateFontW(-px(sz), 0, 0, 0, w, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, n); };
    fSmall = mk(12, 400, L"Segoe UI"); fBody = mk(13.5, 400, L"Segoe UI"); fBold = mk(13.5, 600, L"Segoe UI Semibold");
    fBig = mk(25, 600, L"Segoe UI Semibold"); fTitle = mk(19, 600, L"Segoe UI Semibold");
}
static void text(HDC dc, const wstring& s, RECT r, HFONT f, COLORREF c, UINT fl = DT_LEFT) {
    SelectObject(dc, f); SetTextColor(dc, c); SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s.c_str(), -1, &r, fl | DT_NOPREFIX | (fl & DT_WORDBREAK ? 0 : DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS));
}
static int textW(HDC dc, const wstring& s, HFONT f) { SelectObject(dc, f); SIZE z; GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &z); return z.cx; }
static void round(Gdiplus::Graphics& g, RECT r, double rad, COLORREF c, int a = 255) {
    Gdiplus::GraphicsPath p; float d = (float)(rad * 2 * S), x = (float)r.left, y = (float)r.top, w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
    if (w <= 0 || h <= 0) return; d = min(d, min(w, h));
    p.AddArc(x, y, d, d, 180, 90); p.AddArc(x + w - d, y, d, d, 270, 90); p.AddArc(x + w - d, y + h - d, d, d, 0, 90); p.AddArc(x, y + h - d, d, d, 90, 90); p.CloseFigure();
    Gdiplus::SolidBrush b(gc(c, a)); g.FillPath(&b, &p);
}
static void button(HDC dc, Gdiplus::Graphics& g, RECT r, const wstring& s, int id, bool primary = false, bool on = true) {
    bool hov = on && in(r, mouse) && dragOff < 0; COLORREF bg = primary && on ? (g_dark ? 0xC66A1E : 0xBE641B) : T.btn;
    round(g, r, 6, bg); if (hov) round(g, r, 6, primary || g_dark ? 0xFFFFFF : 0, 22); g.Flush();
    text(dc, s, r, fBody, !on ? T.sub : primary ? 0xFFFFFF : T.text, DT_CENTER); if (on) hits.push_back({ r, id });
}
static void sortRows(bool force) {
    // Keep rows still while the pointer is over the list, so nothing jumps just before a click.
    bool hold = !force && in(listR, mouse) && !rows.empty();
    map<wstring, size_t> pos; if (hold) for (size_t i = 0; i < rows.size(); i++) pos[rows[i].key] = i;
    rows = cur.apps;
    auto val = [](const AppRow& a) { return sortCol == 1 ? a.cpu : sortCol == 2 ? (double)a.mem : sortCol == 3 ? a.io : a.gpu; };
    std::stable_sort(rows.begin(), rows.end(), [&](const AppRow& a, const AppRow& b) {
        if (hold) { auto x = pos.find(a.key), y = pos.find(b.key); size_t p = x == pos.end() ? 1u << 30 : x->second, q = y == pos.end() ? 1u << 30 : y->second; return p < q; }
        if (sortCol == 0) { int c = lstrcmpiW(a.name.c_str(), b.name.c_str()); return sortDesc ? c < 0 : c > 0; }
        double x = val(a), y = val(b); if (sortCol != 2) { x = std::round(x * 10); y = std::round(y * 10); }
        if (x != y) return sortDesc ? x > y : x < y;
        return a.mem > b.mem;
    });
}
static void clampScroll() { scrollY = std::clamp(scrollY, 0, max(0, contentH - (int)(listR.bottom - listR.top))); }

static void card(HDC dc, Gdiplus::Graphics& g, RECT r, int i, const wchar_t* label, wstring value, wstring detail, bool ok) {
    round(g, r, 10, T.card); int p = px(14);
    RECT gr = { r.left + p, r.top + px(66), r.right - p, r.bottom - px(34) };
    auto& h = hist[i]; double top = 100; if (i == 3) { top = 128 * 1024; for (double v : h) top = max(top, v * 1.1); }
    float w = (float)(gr.right - gr.left), ht = (float)(gr.bottom - gr.top); int hov = -1;
    auto X = [&](int k) { return gr.left + w * (HIST - (int)h.size() + k) / (HIST - 1); };
    auto Y = [&](double v) { return gr.bottom - (float)(ht * min(1.0, v / top)); };
    Gdiplus::Pen base(gc(T.line), 1); g.DrawLine(&base, (int)gr.left, (int)gr.bottom, (int)gr.right, (int)gr.bottom);
    if (ok && h.size() > 1) {
        vector<Gdiplus::PointF> pts; for (int k = 0; k < (int)h.size(); k++) pts.push_back({ X(k), Y(h[k]) });
        auto area = pts; area.push_back({ X((int)h.size() - 1), (float)gr.bottom }); area.push_back({ X(0), (float)gr.bottom });
        Gdiplus::SolidBrush b(gc(T.accent, g_dark ? 48 : 30)); g.FillPolygon(&b, area.data(), (int)area.size());
        Gdiplus::Pen ln(gc(T.accent), (float)(2 * S)); ln.SetLineJoin(Gdiplus::LineJoinRound); g.DrawLines(&ln, pts.data(), (int)pts.size());
        RECT hz = { gr.left, r.top, gr.right + 1, r.bottom };
        if (in(hz, mouse) && w > 0) {
            int k = (int)std::lround((mouse.x - gr.left) / w * (HIST - 1)) - (HIST - (int)h.size());
            if (k >= 0 && k < (int)h.size()) {
                hov = k; Gdiplus::Pen cr(gc(T.sub, 130), 1); g.DrawLine(&cr, X(k), (float)gr.top, X(k), (float)gr.bottom);
                float d = (float)(4 * S); Gdiplus::SolidBrush ring(gc(T.card)), dot(gc(T.accent));
                g.FillEllipse(&ring, X(k) - d - 2, Y(h[k]) - d - 2, d * 2 + 4, d * 2 + 4); g.FillEllipse(&dot, X(k) - d, Y(h[k]) - d, d * 2, d * 2);
            }
        }
    }
    g.Flush();
    if (hov >= 0) {
        int ago = (int)h.size() - 1 - hov; value = i == 3 ? rateStr(h[hov]) : fmt(L"%.0f%%", h[hov]);
        detail = ago ? plural(ago, L"second ago", L"seconds ago") : L"Now";
    }
    text(dc, label, { r.left + p, r.top + px(9), r.right - p, r.top + px(29) }, fBody, T.sub);
    text(dc, ok ? value : L"\x2013", { r.left + p, r.top + px(28), r.right - px(6), r.top + px(62) }, fBig, T.text);
    text(dc, ok ? detail : L"Not reported by this PC", { r.left + p, r.bottom - px(29), r.right - px(8), r.bottom - px(8) }, fSmall, T.sub);
}

static void scrollbar(Gdiplus::Graphics& g) {
    int vis = listR.bottom - listR.top; thumbR = {}; if (contentH <= vis) return;
    int th = max(px(30), (int)((double)vis * vis / contentH)), y = listR.top + (int)((double)(vis - th) * scrollY / (contentH - vis));
    thumbR = { listR.right - px(9), y, listR.right - px(3), y + th };
    RECT grab = { thumbR.left - px(4), thumbR.top, listR.right, thumbR.bottom };
    round(g, thumbR, 3, T.sub, dragOff >= 0 || in(grab, mouse) ? 200 : 110); hits.push_back({ grab, H_THUMB });
}

static void drawTemps(HDC dc, Gdiplus::Graphics& g, RECT r) {
    round(g, r, 10, T.card); int w = (r.right - r.left) / 3; const wchar_t* word[] = { L"Normal", L"Warm", L"Hot" };
    for (int i = 0; i < 3; i++) {
        int x = r.left + i * w + px(14), e = r.left + (i + 1) * w - px(6); double t = cur.temp[i]; bool ok = t > T_NONE;
        if (i) { Gdiplus::Pen ln(gc(T.line), 1); g.DrawLine(&ln, (int)(r.left + i * w), (int)(r.top + px(12)), (int)(r.left + i * w), (int)(r.bottom - px(12))); }
        wstring v = ok ? fmt(L"%.0f\x00B0" L"C", t) : t == T_IDLE ? L"Resting" : L"\x2013";
        wstring d = ok ? wstring(word[heat(i, t)]) + fmt(L", peak %.0f\x00B0", peak[i]) : t == T_IDLE ? L"Shown while it works" : t == T_STUCK ? L"The sensor is stuck on one number" : t == T_NOBATTERY ? L"No battery" : L"Not shared by this PC";
        g.Flush(); text(dc, wstring(PART[i]) + L" temperature", { x, r.top + px(8), e, r.top + px(28) }, fBody, T.sub);
        text(dc, v, { x, r.top + px(28), e, r.top + px(55) }, fTitle, T.text); int dx = x + textW(dc, v, fTitle) + px(12);
        if (ok) {
            COLORREF col[] = { 0x23AC0A, 0x15B3FB, 0x3D3CDC }; float k = (float)(9 * S); Gdiplus::SolidBrush b(gc(col[heat(i, t)]));
            g.FillEllipse(&b, (float)dx, (float)(r.top + px(42)) - k / 2, k, k); g.Flush(); dx += px(15);
        }
        text(dc, d, { dx, r.top + px(29), e, r.top + px(55) }, fSmall, T.sub);
    }
}

static void drawActivity(HDC dc, Gdiplus::Graphics& g, RECT c) {
    int m = px(18), y = px(62), gap = px(10), w = (c.right - 2 * m - 4 * gap) / 5, h = px(138);
    auto R = [&](int i) { int x = m + i * (w + gap); return RECT{ x, y, i == 4 ? c.right - m : x + w, y + h }; };
    card(dc, g, R(0), 0, L"Processor", fmt(L"%.0f%%", cur.cpu), (cur.ghz > 0.1 ? fmt(L"%.1f GHz, ", cur.ghz) : L"") + plural(cur.procs, L"process", L"processes"), true);
    card(dc, g, R(1), 1, L"Memory", fmt(L"%.0f%%", cur.mem), bytesStr((double)cur.memUsed) + L" of " + bytesStr((double)cur.memTotal), true);
    card(dc, g, R(2), 2, L"Disk", fmt(L"%.0f%%", cur.disk), rateStr(cur.diskRate), cur.diskOk);
    card(dc, g, R(3), 3, L"Network", rateStr(cur.netDown + cur.netUp), L"\x2193 " + rateStr(cur.netDown) + L"  \x2191 " + rateStr(cur.netUp), true);
    card(dc, g, R(4), 4, L"Graphics", fmt(L"%.0f%%", cur.gpu), cur.gpuName, cur.gpuOk);

    RECT st = { m, y + h + gap, c.right - m, y + h + gap + px(62) }; drawTemps(dc, g, st);
    RECT pn = { m, st.bottom + gap, c.right - m, c.bottom - m }; round(g, pn, 10, T.card);
    int hd = px(38), ft = px(54), rh = px(34), pad = px(14); listR = { pn.left, pn.top + hd, pn.right, pn.bottom - ft };
    int cw = px(108), rightEdge = pn.right - px(16); int cx[6]; cx[0] = pn.left + pad; for (int i = 1; i <= 5; i++) cx[i] = rightEdge - (5 - i) * cw;
    const wchar_t* names[] = { L"App", L"Processor", L"Memory", L"Read + write", L"Graphics" };
    g.Flush();
    for (int i = 0; i < 5; i++) {
        RECT r = { cx[i], pn.top, cx[i + 1], listR.top }; bool on = sortCol == i; bool hov = in(r, mouse);
        RECT t = r; if (i) t.right -= px(10);
        if (on) { // small triangle showing the sort direction
            bool upw = i == 0 ? sortDesc : !sortDesc; float ax = i ? (float)t.right + 3 * S : (float)(t.left + textW(dc, names[i], fBold) + 5 * S), ay = (float)(r.top + r.bottom) / 2, k = (float)(3 * S), d = upw ? -k / 2 : k / 2;
            Gdiplus::PointF tri[] = { { ax, ay - d }, { ax + 2 * k, ay - d }, { ax + k, ay + d } }; Gdiplus::SolidBrush tb(gc(T.text)); g.FillPolygon(&tb, tri, 3); g.Flush();
        }
        text(dc, names[i], t, on ? fBold : fBody, on || hov ? T.text : T.sub, i ? DT_RIGHT : DT_LEFT); hits.push_back({ r, H_COL + i });
    }
    Gdiplus::Pen ln(gc(T.line), 1); g.DrawLine(&ln, (int)pn.left, (int)listR.top - 1, (int)pn.right - 1, (int)listR.top - 1); g.DrawLine(&ln, (int)pn.left, (int)listR.bottom, (int)pn.right - 1, (int)listR.bottom);
    contentH = (int)rows.size() * rh; clampScroll();
    g.SetClip(Gdiplus::Rect(listR.left, listR.top, listR.right - listR.left, max(0L, listR.bottom - listR.top)));
    HRGN rg = CreateRectRgnIndirect(&listR); const AppRow* sel = 0;
    for (auto& a : rows) if (a.key == selKey) sel = &a;
    for (int i = max(0, scrollY / rh); i < (int)rows.size(); i++) {
        auto& a = rows[i]; int ry = listR.top + i * rh - scrollY; if (ry >= listR.bottom) break;
        RECT r = { pn.left, ry, pn.right, ry + rh }, vis; IntersectRect(&vis, &r, &listR); bool isSel = &a == sel;
        if (isSel) { Gdiplus::SolidBrush b(gc(T.accent, g_dark ? 70 : 45)); g.FillRectangle(&b, (int)r.left, ry, (int)(r.right - r.left), rh); }
        else if (in(vis, mouse) && dragOff < 0) { Gdiplus::SolidBrush b(gc(T.hover)); g.FillRectangle(&b, (int)r.left, ry, (int)(r.right - r.left), rh); }
        double share[] = { a.cpu / 60, cur.memTotal ? (double)a.mem / cur.memTotal * 2.5 : 0, a.io / 3e7, a.gpu / 60 };
        for (int k = 0; k < 4; k++) if (share[k] > 0.02 && !isSel)
            round(g, { cx[k + 1] + px(28), ry + px(4), cx[k + 2] - px(2), ry + rh - px(4) }, 4, T.accent, (int)(12 + min(1.0, share[k]) * 95));
        g.Flush(); SelectClipRgn(dc, rg);
        if (a.icon) DrawIconEx(dc, cx[0], ry + (rh - px(16)) / 2, a.icon, px(16), px(16), 0, 0, DI_NORMAL);
        text(dc, a.name + (a.pids.size() > 1 ? fmt(L"  (%d)", (int)a.pids.size()) : L""), { cx[0] + px(26), ry, cx[1] + px(20), ry + rh }, fBody, T.text);
        wstring v[] = { a.cpu < 0.05 ? L"0%" : fmt(L"%.1f%%", a.cpu), bytesStr((double)a.mem), a.io < 1024 ? L"0 KB/s" : rateStr(a.io), a.gpu < 0.05 ? L"0%" : fmt(L"%.1f%%", a.gpu) };
        bool zero[] = { a.cpu < 0.05, false, a.io < 1024, a.gpu < 0.05 };
        for (int k = 0; k < 4; k++) text(dc, v[k], { cx[k + 1], ry, cx[k + 2] - px(10), ry + rh }, fBody, zero[k] ? T.sub : T.text, DT_RIGHT);
        SelectClipRgn(dc, 0); hits.push_back({ vis, H_ROW + i });
    }
    DeleteObject(rg); scrollbar(g); g.ResetClip();
    RECT b = { pn.right - pad - px(110), listR.bottom + px(11), pn.right - pad, pn.bottom - px(11) }; button(dc, g, b, L"Close app", H_CLOSE, true, sel && !sel->system);
    wstring s = !note.empty() ? note : !sel ? L"Pick an app to close it." : sel->system ? sel->name + L" is part of Windows, so it's best left running." : sel->name + L" selected.";
    text(dc, s, { pn.left + pad, listR.bottom, b.left - pad, pn.bottom }, fBody, T.sub);
}

static void drawHealth(HDC dc, Gdiplus::Graphics& g, RECT c) {
    int m = px(18), y = px(62); RECT pn = { m, y, c.right - m, c.bottom - m }; round(g, pn, 10, T.card);
    int hd = px(64), pad = px(18); int bad = 0, look = 0, na = 0; for (auto& h : health) { bad += h.level == 2; look += h.level == 1; na += h.level == 3; }
    bool busy = g_healthBusy; RECT r1 = { pn.right - pad - px(112), y + px(16), pn.right - pad, y + px(48) }, r2 = { r1.left - px(122), r1.top, r1.left - px(10), r1.bottom };
    button(dc, g, r1, L"Check again", H_RECHECK, false, !busy); button(dc, g, r2, L"Save report", H_REPORT, true, !busy && !health.empty());
    wstring s = busy ? L"Checking your PC\x2026" : bad ? plural(bad, L"problem", L"problems") + L" to deal with" + (look ? fmt(L", %d worth a look", look) : L"") : look ? plural(look, L"thing", L"things") + L" worth a look" : na ? fmt(L"No problems found, %d not checked", na) : wstring(L"Everything looks good");
    g.Flush(); text(dc, s, { pn.left + pad, y, r2.left - px(8), y + hd }, fTitle, T.text);
    if (!note.empty()) { RECT f = { pn.left + pad, pn.bottom - px(34), pn.right - pad, pn.bottom }; text(dc, note, f, fBody, T.sub); }
    listR = { pn.left, y + hd, pn.right, pn.bottom - (note.empty() ? px(8) : px(36)) };
    Gdiplus::Pen ln(gc(T.line), 1); g.DrawLine(&ln, (int)pn.left, (int)listR.top - 1, (int)pn.right - 1, (int)listR.top - 1);
    HRGN rg = CreateRectRgnIndirect(&listR); g.SetClip(Gdiplus::Rect(listR.left, listR.top, listR.right - listR.left, max(0L, listR.bottom - listR.top)));
    int total = 0; COLORREF col[] = { 0x23AC0A, 0x15B3FB, 0x3D3CDC, T.sub }; const wchar_t* word[] = { L"Good", L"Worth a look", L"Problem", L"Not available" };
    for (size_t i = 0; i < health.size(); i++) {
        auto& h = health[i]; int bw = h.button.empty() ? 0 : textW(dc, h.button, fBody) + px(28);
        int tl = pn.left + pad + px(36), tr = pn.right - pad - px(10) - (bw ? bw + px(16) : 0); RECT mr = { 0, 0, tr - tl, 0 };
        SelectObject(dc, fBody); DrawTextW(dc, h.text.c_str(), -1, &mr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        int ih = px(12) + px(20) + mr.bottom + px(13), iy = listR.top + total - scrollY; total += ih;
        if (iy > listR.bottom || iy + ih < listR.top) continue;
        float d = (float)(20 * S), ix = (float)(pn.left + pad), jy = (float)(iy + px(14)); Gdiplus::SolidBrush b(gc(col[h.level])); g.FillEllipse(&b, ix, jy, d, d);
        Gdiplus::Pen w(gc(h.level == 1 ? 0x191919 : h.level == 3 ? T.card : 0xFFFFFF), (float)(2 * S)); w.SetStartCap(Gdiplus::LineCapRound); w.SetEndCap(Gdiplus::LineCapRound);
        auto L = [&](double a, double e, double f, double q) { g.DrawLine(&w, ix + (float)(a * S), jy + (float)(e * S), ix + (float)(f * S), jy + (float)(q * S)); };
        if (h.level == 0) { L(6, 10.5, 9, 13.5); L(9, 13.5, 14, 7); } else if (h.level == 2) { L(7, 7, 13, 13); L(13, 7, 7, 13); } else if (h.level == 1) { L(10, 5.5, 10, 10.5); L(10, 14, 10, 14.1); } else L(6.5, 10, 13.5, 10);
        g.DrawLine(&ln, tl, iy + ih - 1, (int)(pn.right - pad), iy + ih - 1); g.Flush();
        SelectClipRgn(dc, rg);
        text(dc, h.title, { tl, iy + px(11), tr, iy + px(32) }, fBold, T.text); int tw = textW(dc, h.title, fBold);
        text(dc, word[h.level], { tl + tw + px(10), iy + px(11), tr, iy + px(32) }, fSmall, T.sub);
        text(dc, h.text, { tl, iy + px(32), tr, iy + ih }, fBody, T.sub, DT_WORDBREAK);
        if (bw) {
            RECT br = { pn.right - pad - px(10) - bw, iy + ih / 2 - px(15), pn.right - pad - px(10), iy + ih / 2 + px(15) }; button(dc, g, br, h.button, H_ACT + (int)i);
            RECT v; IntersectRect(&v, &br, &listR); hits.back().r = v; // only the visible part is clickable
        }
        SelectClipRgn(dc, 0);
    }
    DeleteObject(rg); contentH = total; int before = scrollY; clampScroll(); if (before != scrollY) InvalidateRect(g_wnd, 0, FALSE);
    scrollbar(g); g.ResetClip();
}

static void paint(HDC out) {
    RECT c; GetClientRect(g_wnd, &c); if (c.right < 1 || c.bottom < 1) return;
    HDC dc = CreateCompatibleDC(out); HBITMAP bm = CreateCompatibleBitmap(out, c.right, c.bottom); HGDIOBJ ob = SelectObject(dc, bm), of = GetCurrentObject(dc, OBJ_FONT);
    {
        Gdiplus::Graphics g(dc); g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias); g.Clear(gc(T.bg)); hits.clear(); g.Flush();
        const wchar_t* n[] = { L"Activity", L"Health check" }; int x = px(18);
        RECT seg = { x, px(14), x + px(232), px(48) }; round(g, seg, 8, T.btn);
        for (int i = 0; i < 2; i++) {
            RECT r = { x + px(3) + i * px(113), px(17), x + px(3) + (i + 1) * px(113), px(45) };
            if (tab == i) round(g, r, 6, g_dark ? 0x484848 : 0xFFFFFF);
            g.Flush(); text(dc, n[i], r, tab == i ? fBold : fBody, tab == i || in(r, mouse) ? T.text : T.sub, DT_CENTER); hits.push_back({ r, H_TAB + i });
        }
        text(dc, L"PC on for " + durStr(GetTickCount64() / 1000), { seg.right + px(12), px(14), c.right - px(20), px(48) }, fBody, T.sub, DT_RIGHT);
        if (tab == 0) drawActivity(dc, g, c); else drawHealth(dc, g, c);
        g.Flush();
    }
    BitBlt(out, 0, 0, c.right, c.bottom, dc, 0, 0, SRCCOPY); SelectObject(dc, of); SelectObject(dc, ob); DeleteObject(bm); DeleteDC(dc);
}

static void runHealth() {
#ifndef DEMO
    if (g_healthBusy.exchange(true)) return;
    healthRan = true; note.clear(); double a = 0; for (double v : hist[0]) a += v; if (!hist[0].empty()) a /= hist[0].size();
    std::thread(healthThread, cur, a, Peaks{ { peak[0], peak[1], peak[2] } }).detach();
#endif
    InvalidateRect(g_wnd, 0, FALSE);
}

static BOOL CALLBACK askClose(HWND h, LPARAM p) {
    auto* s = (std::pair<std::set<DWORD>, int>*)p; DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (s->first.count(pid) && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) { PostMessageW(h, WM_CLOSE, 0, 0); s->second++; }
    return TRUE;
}
static void closeApp() {
    AppRow a; for (auto& r : rows) if (r.key == selKey) a = r;
    if (a.key.empty() || a.system) return;
    TASKDIALOG_BUTTON b[] = { { 101, L"Close it normally\nIt can still ask you to save your work." }, { 102, L"Force it to quit\nFor an app that is frozen. Unsaved work is lost." } };
    wstring t = L"Close " + a.name + L"?"; TASKDIALOGCONFIG d = { sizeof d }; d.hwndParent = g_wnd; d.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    d.pszWindowTitle = L"Pulse"; d.pszMainInstruction = t.c_str(); d.cButtons = 2; d.pButtons = b; d.nDefaultButton = 101; d.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    int pick = 0; if (FAILED(TaskDialogIndirect(&d, &pick, 0, 0))) return;
    if (pick == 101) {
        std::pair<std::set<DWORD>, int> s; for (DWORD p : a.pids) if (lower(pathOf(p)) == a.key) s.first.insert(p);
        EnumWindows(askClose, (LPARAM)&s);
        note = s.second ? L"Asked " + a.name + L" to close." : a.name + L" has no open window, so it can only be forced to quit.";
    } else if (pick == 102) {
        int ok = 0, fail = 0;
        for (DWORD p : a.pids) {
            // The number may have been handed to another program while the question was on screen, so check again.
            HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p);
            if (!h) { if (lower(pathOf(p)) == a.key) fail++; continue; }
            wchar_t n[1024]; DWORD z = 1024;
            if (QueryFullProcessImageNameW(h, 0, n, &z) && lower(wstring(n, z)) == a.key) {
                if (TerminateProcess(h, 1)) ok++; else if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0) fail++;
            }
            CloseHandle(h);
        }
        note = fail ? L"Windows wouldn't let Pulse stop " + a.name + L"." : a.name + (ok ? L" was stopped." : L" had already closed.");
    } else return;
    SetTimer(g_wnd, 1, 6000, 0); InvalidateRect(g_wnd, 0, FALSE);
}

static void saveReport() {
    wchar_t p[MAX_PATH]; if (FAILED(SHGetFolderPathW(0, CSIDL_DESKTOPDIRECTORY, 0, 0, p))) return;
    SYSTEMTIME t; GetLocalTime(&t);
    const wchar_t* cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion"; const wchar_t* bios = L"HARDWARE\\DESCRIPTION\\System\\BIOS";
    wstring o = fmt(L"Pulse report, %04d-%02d-%02d %02d:%02d\n\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    o += L"PC: " + regStr(HKEY_LOCAL_MACHINE, bios, L"SystemManufacturer") + L" " + regStr(HKEY_LOCAL_MACHINE, bios, L"SystemProductName") + L"\n";
    o += L"Windows: " + regStr(HKEY_LOCAL_MACHINE, cv, L"ProductName") + L" " + regStr(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion") + L", build " + regStr(HKEY_LOCAL_MACHINE, cv, L"CurrentBuild") + L"\n";
    o += L"Processor: " + regStr(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString") + L"\n";
    o += L"Memory: " + bytesStr((double)cur.memTotal) + L"\n";
    for (auto& g : cur.gpus) o += L"Graphics: " + g.name + (g.vram > (64u << 20) ? L", " + bytesStr((double)g.vram) + L" of its own memory" : L"") + L"\n";
    o += fmt(L"\nRight now: processor %.0f%%, memory %.0f%%, disk %ls, graphics %ls, network ", cur.cpu, cur.mem, cur.diskOk ? fmt(L"%.0f%%", cur.disk).c_str() : L"not reported", cur.gpuOk ? fmt(L"%.0f%%", cur.gpu).c_str() : L"not reported") + rateStr(cur.netDown + cur.netUp) + L"\n";
    for (int i = 0; i < 3; i++) {
        double c = cur.temp[i]; o += wstring(PART[i]) + L" temperature: " + (c > T_NONE ? fmt(L"%.1f C", c) : c == T_IDLE ? wstring(L"chip is resting") : c == T_STUCK ? wstring(L"sensor never changes") : c == T_NOBATTERY ? wstring(L"no battery") : wstring(L"not shared by this PC"));
        o += (peak[i] > T_NONE ? fmt(L", highest %.1f C", peak[i]) : L"") + L"\n";
    }
    o += L"\nHEALTH CHECK\n";
    const wchar_t* word[] = { L"Good", L"Worth a look", L"Problem", L"Not available" };
    for (auto& h : health) o += wstring(L"[") + word[h.level] + L"] " + h.title + L": " + h.text + L"\n";
    o += L"\nBIGGEST APPS (processor, memory, read + write, graphics)\n";
    auto a = cur.apps; std::sort(a.begin(), a.end(), [](const AppRow& x, const AppRow& y) { return x.mem > y.mem; });
    std::stable_sort(a.begin(), a.end(), [](const AppRow& x, const AppRow& y) { return (x.cpu > 2) > (y.cpu > 2); });
    for (size_t i = 0; i < a.size() && i < 25; i++) o += a[i].name + fmt(L": %.1f%%, ", a[i].cpu) + bytesStr((double)a[i].mem) + L", " + rateStr(a[i].io) + fmt(L", %.1f%%\n", a[i].gpu);
    wstring crlf; for (wchar_t ch : o) { if (ch == L'\n') crlf += L'\r'; crlf += ch; }
    int n = WideCharToMultiByte(CP_UTF8, 0, crlf.c_str(), (int)crlf.size(), 0, 0, 0, 0); std::string u(n, 0); WideCharToMultiByte(CP_UTF8, 0, crlf.c_str(), (int)crlf.size(), &u[0], n, 0, 0); u = "\xEF\xBB\xBF" + u;
    wstring name = fmt(L"Pulse report %04d-%02d-%02d %02d.%02d.txt", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute), f = wstring(p) + L"\\" + name;
    HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, 0, CREATE_ALWAYS, 0, 0); DWORD wr = 0; bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, u.data(), (DWORD)u.size(), &wr, 0) && wr == u.size();
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    note = ok ? L"Saved to your desktop as \x201C" + name + L"\x201D." : L"The report couldn't be saved to your desktop."; SetTimer(g_wnd, 1, 9000, 0); InvalidateRect(g_wnd, 0, FALSE);
}

static void setTab(int t) { tab = t; scrollY = 0; note.clear(); if (t == 1 && !healthRan) runHealth(); InvalidateRect(g_wnd, 0, FALSE); }
static void click(int id) {
    if (id == H_TAB || id == H_TAB + 1) setTab(id - H_TAB);
    else if (id >= H_COL && id < H_COL + 5) { int c = id - H_COL; if (sortCol == c) sortDesc = !sortDesc; else { sortCol = c; sortDesc = true; } scrollY = 0; sortRows(true); }
    else if (id == H_CLOSE) closeApp(); else if (id == H_RECHECK) runHealth(); else if (id == H_REPORT) saveReport();
    else if (id >= H_ACT && id - H_ACT < (int)health.size()) {
        wstring a = health[id - H_ACT].action; if (a == L"perfmon /rel") ShellExecuteW(g_wnd, 0, L"perfmon.exe", L"/rel", 0, SW_SHOW); else ShellExecuteW(g_wnd, 0, a.c_str(), 0, 0, SW_SHOW);
    }
    InvalidateRect(g_wnd, 0, FALSE);
}
static void selectBy(int d) {
    if (tab || rows.empty()) { scrollY += d * px(34); InvalidateRect(g_wnd, 0, FALSE); return; }
    int i = -1; for (size_t k = 0; k < rows.size(); k++) if (rows[k].key == selKey) i = (int)k;
    i = std::clamp(i < 0 ? 0 : i + d, 0, (int)rows.size() - 1); selKey = rows[i].key; note.clear();
    int rh = px(34), vis = listR.bottom - listR.top; if (i * rh < scrollY) scrollY = i * rh; if ((i + 1) * rh > scrollY + vis) scrollY = (i + 1) * rh - vis;
    InvalidateRect(g_wnd, 0, FALSE);
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_SNAP: {
        Snapshot s; { std::lock_guard<std::mutex> k(g_mx); s = g_shared; }
        if (!s.hasApps) { s.apps = cur.apps; s.procs = cur.procs; } cur = s;
        double v[] = { s.cpu, s.mem, s.disk, s.netDown + s.netUp, s.gpu };
        for (int i = 0; i < 5; i++) { hist[i].push_back(v[i]); while ((int)hist[i].size() > HIST) hist[i].pop_front(); }
        for (int i = 0; i < 3; i++) peak[i] = s.temp[i] == T_STUCK ? T_NONE : max(peak[i], s.temp[i]);
        if (tab == 0) sortRows(false);
        if (!IsIconic(h)) InvalidateRect(h, 0, FALSE); return 0; }
    case WM_HEALTH: { std::lock_guard<std::mutex> k(g_mx); health = g_healthShared; InvalidateRect(h, 0, FALSE); return 0; }
    case WM_TIMER: KillTimer(h, 1); note.clear(); InvalidateRect(h, 0, FALSE); return 0;
    case WM_PAINT: { PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); paint(dc); EndPaint(h, &ps); return 0; }
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: g_hidden = w == SIZE_MINIMIZED; InvalidateRect(h, 0, FALSE); return 0;
    case WM_GETMINMAXINFO: ((MINMAXINFO*)l)->ptMinTrackSize = { px(860), px(590) }; return 0;
    case WM_DPICHANGED: { S = LOWORD(w) / 96.0; loadFonts(); RECT* r = (RECT*)l; SetWindowPos(h, 0, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); return 0; }
    case WM_SETTINGCHANGE: loadTheme(); InvalidateRect(h, 0, FALSE); return 0;
    case WM_MOUSEMOVE: {
        mouse = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; if (!tracking) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; tracking = TrackMouseEvent(&t); }
        if (dragOff >= 0) { int vis = listR.bottom - listR.top, th = thumbR.bottom - thumbR.top; if (vis > th) scrollY = (int)((double)(mouse.y - dragOff - listR.top) * (contentH - vis) / (vis - th)); clampScroll(); }
        InvalidateRect(h, 0, FALSE); return 0; }
    case WM_MOUSELEAVE: tracking = false; mouse = { -1, -1 }; InvalidateRect(h, 0, FALSE); return 0;
    case WM_LBUTTONDOWN: {
        mouse = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; pressed = hitAt(mouse); SetCapture(h);
        if (pressed == H_THUMB) dragOff = mouse.y - thumbR.top;
        else if (pressed >= H_ROW && pressed < H_ACT && pressed - H_ROW < (int)rows.size()) { selKey = rows[pressed - H_ROW].key; note.clear(); }
        InvalidateRect(h, 0, FALSE); return 0; }
    case WM_LBUTTONUP: { ReleaseCapture(); POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; int id = hitAt(p), was = pressed; pressed = 0; dragOff = -1; if (id && id == was) click(id); InvalidateRect(h, 0, FALSE); return 0; }
    case WM_CAPTURECHANGED: dragOff = -1; return 0;
    case WM_MOUSEWHEEL: { wheelAcc += GET_WHEEL_DELTA_WPARAM(w); int d = wheelAcc * px(102) / 120; if (d) { scrollY -= d; wheelAcc = 0; } clampScroll(); InvalidateRect(h, 0, FALSE); return 0; }
    case WM_KEYDOWN:
        if (w == VK_TAB) setTab(1 - tab); else if (w == VK_DOWN) selectBy(1); else if (w == VK_UP) selectBy(-1); else if (w == VK_NEXT) selectBy(10); else if (w == VK_PRIOR) selectBy(-10);
        else if (w == VK_DELETE && !tab) closeApp(); else if (w == VK_F5 && tab) runHealth(); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

#ifdef DEMO
#include "demo.h"
#endif

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CreateMutexW(0, FALSE, L"Local\\PulseActivityMonitor");
    if (GetLastError() == ERROR_ALREADY_EXISTS) { HWND o = FindWindowW(L"PulseWindow", 0); if (o) { if (IsIconic(o)) ShowWindow(o, SW_RESTORE); SetForegroundWindow(o); return 0; } }
    CoInitializeEx(0, COINIT_APARTMENTTHREADED);
    ULONG_PTR gt; Gdiplus::GdiplusStartupInput gi; Gdiplus::GdiplusStartup(&gt, &gi, 0);
    WNDCLASSEXW wc = { sizeof wc }; wc.lpfnWndProc = proc; wc.hInstance = inst; wc.lpszClassName = L"PulseWindow"; wc.hCursor = LoadCursor(0, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1)); wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0); RegisterClassExW(&wc);
    S = GetDpiForSystem() / 96.0; T = LIGHT;
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0); int W = min(px(980), (int)(wa.right - wa.left)), H = min(px(760), (int)(wa.bottom - wa.top));
    g_wnd = CreateWindowExW(0, wc.lpszClassName, L"Pulse", WS_OVERLAPPEDWINDOW, wa.left + (wa.right - wa.left - W) / 2, wa.top + (wa.bottom - wa.top - H) / 2, W, H, 0, 0, inst, 0);
    S = GetDpiForWindow(g_wnd) / 96.0; loadFonts(); loadTheme();
    g_stop = CreateEventW(0, TRUE, FALSE, 0);
#ifdef DEMO
    demo(); ShowWindow(g_wnd, show);
#else
    ShowWindow(g_wnd, show); std::thread s(samplerThread);
#endif
    MSG m; while (GetMessageW(&m, 0, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    SetEvent(g_stop);
#ifndef DEMO
    s.join();
#endif
    ExitProcess(0); // a health check may still be waiting on Windows; don't hold the app open for it
}
