// Pulse for Linux: a small activity monitor and health check.
// One program, GTK 3, no background service, no administrator rights, no network use.
#define GLIB_VERSION_MAX_ALLOWED GLIB_VERSION_2_64 // keeps the program working on systems from 2020 onward
#define GLIB_VERSION_MIN_REQUIRED GLIB_VERSION_2_64
#include <gtk/gtk.h>
#include <gio/gdesktopappinfo.h>
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <utmp.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

using std::string; using std::vector; using std::map; using std::max; using std::min;
typedef unsigned long long u64;
static const int HIST = 60;

// ---------------------------------------------------------------- helpers
static string fmt(const char* f, ...) G_GNUC_PRINTF(1, 2);
static string fmt(const char* f, ...) { va_list a; va_start(a, f); char* s = g_strdup_vprintf(f, a); va_end(a); string r = s; g_free(s); return r; }
static bool has(const string& s, const char* part) { return s.find(part) != string::npos; }
static bool starts(const string& s, const char* p) { return s.compare(0, strlen(p), p) == 0; }
static string trim(string s) { while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back(); size_t i = 0; while (i < s.size() && isspace((unsigned char)s[i])) i++; return s.substr(i); }
static string baseOf(const string& p) { size_t i = p.rfind('/'); return i == string::npos ? p : p.substr(i + 1); }
static string dirOf(const string& p) { size_t i = p.rfind('/'); return i == string::npos ? "" : p.substr(0, i); }
static string bytesStr(double b) {
    const char* u[] = { "B", "KB", "MB", "GB", "TB" }; int i = 0;
    while (b >= 1000 && i < 4) { b /= 1024; i++; }
    return i < 2 || b >= 100 || (i == 2 && b >= 10) ? fmt("%.0f %s", b, u[i]) : fmt("%.1f %s", b, u[i]);
}
static string rateStr(double b) { return b < 1024 ? string("0 KB/s") : bytesStr(b) + "/s"; }
static string plural(u64 n, const char* one, const char* many) { return fmt("%llu %s", n, n == 1 ? one : many); }
static string durStr(u64 sec) {
    u64 d = sec / 86400, h = sec / 3600 % 24, m = sec / 60 % 60;
    if (d) return plural(d, "day", "days") + (h ? ", " + plural(h, "hour", "hours") : "");
    if (h) return plural(h, "hour", "hours") + (m ? fmt(", %llu min", m) : "");
    return fmt("%llu min", m);
}
static string joinNames(const vector<string>& v, size_t cap) {
    string s; for (size_t i = 0; i < v.size() && i < cap; i++) { if (i) s += ", "; s += v[i]; }
    if (v.size() > cap) s += fmt(" and %d more", (int)(v.size() - cap)); return s;
}
// Everything about the machine is read through at(), so the tests can point Pulse at a folder of pretend sensors.
static string at(const string& p) {
#ifdef TESTS
    if (const char* r = getenv("PULSE_ROOT")) if (starts(p, "/sys") || starts(p, "/var") || starts(p, "/proc/diskstats") || starts(p, "/proc/self/mounts")) return r + p;
#endif
    return p;
}
static bool readFile(const string& path, string& out) {
    out.clear(); FILE* f = fopen(at(path).c_str(), "re"); if (!f) return false;
    char b[8192]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) out.append(b, n);
    bool ok = !ferror(f); fclose(f); return ok;
}
static string readStr(const string& p) { string s; readFile(p, s); return trim(s); }
static double readNum(const string& p, double none = -1) { string s = readStr(p); char* e; double v = strtod(s.c_str(), &e); return s.empty() || e == s.c_str() ? none : v; }
static bool exists(const string& p) { return access(at(p).c_str(), F_OK) == 0; }
static vector<string> list(const string& dir) {
    vector<string> r; if (DIR* d = opendir(at(dir).c_str())) { while (dirent* e = readdir(d)) if (e->d_name[0] != '.') r.push_back(e->d_name); closedir(d); }
    std::sort(r.begin(), r.end()); return r;
}
static string linkOf(const string& p) { char b[4096]; ssize_t n = readlink(at(p).c_str(), b, sizeof b); return n > 0 ? string(b, n) : ""; }
static vector<string> lines(const string& s) {
    vector<string> r; size_t i = 0; while (i < s.size()) { size_t e = s.find('\n', i); if (e == string::npos) e = s.size(); r.push_back(s.substr(i, e - i)); i = e + 1; } return r;
}
static vector<string> words(const string& s) { vector<string> r; size_t i = 0; while (i < s.size()) { while (i < s.size() && isspace((unsigned char)s[i])) i++; size_t b = i; while (i < s.size() && !isspace((unsigned char)s[i])) i++; if (i > b) r.push_back(s.substr(b, i - b)); } return r; }

// ---------------------------------------------------------------- shared data
struct Proc { int pid, parent; u64 started; };
struct AppRow { string key, name, icon; vector<Proc> procs; bool system = false; double cpu = 0, gpu = 0, io = 0; bool ioKnown = false; u64 mem = 0; };
enum { T_NONE = -1000, T_IDLE = -1001, T_NOBATTERY = -1003 };
struct Snapshot {
    double cpu = 0, mem = 0, disk = 0, diskRate = 0, netDown = 0, netUp = 0, gpu = 0, ghz = 0; u64 memUsed = 0, memTotal = 0; int procs = 0;
    bool diskOk = false, gpuOk = false; string gpuName; double temp[3] = { T_NONE, T_NONE, T_NONE }; // processor, graphics, battery, in Celsius or a code above
    vector<AppRow> apps; bool hasApps = false;
};
struct HealthItem { int level; string title, text, button, action; }; // 0 good, 1 look, 2 problem, 3 not available
static std::mutex g_mx; static std::condition_variable g_wake; static bool g_quit = false;
static Snapshot g_shared; static vector<HealthItem> g_healthShared; static std::atomic<bool> g_hidden(false), g_healthBusy(false);
static gboolean onSnap(gpointer); static gboolean onHealth(gpointer);

// ---------------------------------------------------------------- NVIDIA readings, from the driver already on the PC
struct Nvml {
    void *dll = 0, *dev = 0; bool tried = false; string name;
    struct Util { unsigned gpu, mem; }; struct Sample { unsigned pid; u64 t; unsigned sm, mem, enc, dec; };
    int (*fTemp)(void*, int, unsigned*) = 0; int (*fUtil)(void*, Util*) = 0; int (*fProc)(void*, Sample*, unsigned*, u64) = 0; u64 last = 0;
    bool open() {
        if (tried) return dev; tried = true;
        dll = dlopen("libnvidia-ml.so.1", RTLD_NOW | RTLD_LOCAL); if (!dll) return false;
        auto init = (int (*)())dlsym(dll, "nvmlInit_v2"); auto get = (int (*)(unsigned, void**))dlsym(dll, "nvmlDeviceGetHandleByIndex_v2"); auto nm = (int (*)(void*, char*, unsigned))dlsym(dll, "nvmlDeviceGetName");
        fTemp = (decltype(fTemp))dlsym(dll, "nvmlDeviceGetTemperature"); fUtil = (decltype(fUtil))dlsym(dll, "nvmlDeviceGetUtilizationRates"); fProc = (decltype(fProc))dlsym(dll, "nvmlDeviceGetProcessUtilization");
        if (!init || !get || init() || get(0, &dev)) { dev = 0; return false; }
        char b[128] = ""; if (nm && !nm(dev, b, sizeof b)) { name = b; if (starts(name, "NVIDIA ")) name = name.substr(7); }
        return true;
    }
    double temp() { unsigned t = 0; return dev && fTemp && !fTemp(dev, 0, &t) && t ? t : T_NONE; }
    double load() { Util u = {}; return dev && fUtil && !fUtil(dev, &u) ? u.gpu : -1; }
    void perProcess(map<int, double>& out) {
        if (!dev || !fProc) return; vector<Sample> v(256); unsigned n = 256; if (fProc(dev, v.data(), &n, last)) return;
        for (unsigned i = 0; i < n && i < 256; i++) { last = max(last, v[i].t); if (v[i].sm <= 100) out[v[i].pid] = max(out[v[i].pid], (double)v[i].sm); }
    }
};

// ---------------------------------------------------------------- names and icons for programs, from the desktop's own app menu
struct Menu {
    struct Entry { string name, icon; }; map<string, Entry> byExe, byDir;
    static bool generic(const string& b) {
        static const std::set<string> g = { "sh", "bash", "dash", "env", "flatpak", "snap", "gjs", "java", "perl", "python", "python2", "python3", "xdg-open", "pkexec", "sudo", "gapplication", "gtk-launch", "dbus-launch", "dbus-send", "mono", "wine", "wine64" };
        return g.count(b) || starts(b, "python3.");
    }
    void load() {
        vector<string> dirs = { string(g_get_user_data_dir()) };
        for (auto d = g_get_system_data_dirs(); d && *d; d++) dirs.push_back(*d);
        dirs.push_back("/usr/share"); dirs.push_back("/var/lib/flatpak/exports/share"); dirs.push_back("/var/lib/snapd/desktop"); dirs.push_back(string(g_get_user_data_dir()) + "/flatpak/exports/share");
        std::set<string> done;
        for (auto& d : dirs) {
            string base = d + "/applications"; if (!done.insert(base).second) continue;
            for (auto& f : list(base)) if (f.size() > 8 && f.substr(f.size() - 8) == ".desktop") add(base + "/" + f);
        }
    }
    void add(const string& file) {
        GKeyFile* k = g_key_file_new();
        if (g_key_file_load_from_file(k, file.c_str(), G_KEY_FILE_NONE, 0)) {
            auto s = [&](const char* key, bool loc) { char* v = loc ? g_key_file_get_locale_string(k, "Desktop Entry", key, 0, 0) : g_key_file_get_string(k, "Desktop Entry", key, 0); string r = v ? v : ""; g_free(v); return r; };
            string exec = s("Exec", false); Entry e = { s("Name", true), s("Icon", false) }; char** av = 0; int ac = 0; string cmd;
            bool hidden = g_key_file_get_boolean(k, "Desktop Entry", "NoDisplay", 0) || g_key_file_get_boolean(k, "Desktop Entry", "Terminal", 0);
            if (!e.name.empty() && g_shell_parse_argv(exec.c_str(), &ac, &av, 0)) {
                for (int i = 0; i < ac; i++) {
                    string a = av[i];
                    if (starts(a, "--command=")) { cmd = a.substr(10); break; } // Flatpak names the real program here
                    if (cmd.empty() && a != "env" && a != "/usr/bin/env" && !(has(a, "=") && a[0] != '-')) cmd = a;
                }
                g_strfreev(av);
            }
            if (!cmd.empty() && !generic(baseOf(cmd))) {
                put(byExe, baseOf(cmd), e, hidden); char* full = cmd[0] == '/' ? g_strdup(cmd.c_str()) : g_find_program_in_path(cmd.c_str());
                if (full) {
                    if (char* real = realpath(full, 0)) {
                        string r = real, d = dirOf(r); free(real); if (!generic(baseOf(r))) put(byExe, baseOf(r), e, hidden);
                        // Apps such as Chrome keep a launcher next to the real program, in a folder of their own.
                        static const std::set<string> shared = { "/usr/bin", "/bin", "/usr/local/bin", "/usr/sbin", "/usr/games", "/usr/lib", "/usr/libexec", "/snap/bin" };
                        if (!shared.count(d) && !has(d, "/.local/bin")) put(byDir, d, e, hidden);
                    }
                    g_free(full);
                }
            }
        }
        g_key_file_free(k);
    }
    static void put(map<string, Entry>& m, const string& k, const Entry& e, bool hidden) { if (hidden) m.emplace(k, e); else if (!shown.count(&m) || !shown[&m].count(k)) { m[k] = e; shown[&m].insert(k); } }
    static map<void*, std::set<string>> shown;
    const Entry* find(const string& exe, const string& comm) const {
        auto a = byDir.find(dirOf(exe)); if (!exe.empty() && a != byDir.end()) return &a->second;
        for (auto& n : { baseOf(exe), comm }) { if (n.empty() || generic(n)) continue; auto b = byExe.find(n); if (b != byExe.end()) return &b->second; }
        return 0;
    }
};
map<void*, std::set<string>> Menu::shown;

// Programs of the desktop itself: they run under the person's own name, but closing them ends the session or breaks it.
static bool desktopPart(const string& comm, const string& exe) {
    static const char* pre[] = { "gnome-shell", "gnome-session", "gnome-keyring", "gsd-", "gvfs", "goa-", "gdm", "sddm", "lightdm", "mutter", "plasma", "kwin", "ksmserver", "kded", "kglobalaccel", "kactivitymanage", "startplasma", "polkit", "Xorg", "Xwayland", "X", "systemd", "(sd-pam)", "dbus-", "pipewire", "wireplumber", "pulseaudio", "cinnamon", "nemo-desktop", "csd-", "xfce4-", "xfwm4", "xfdesktop", "xfsettingsd", "xfconfd", "mate-", "marco", "lxqt-", "lxsession", "lxpanel", "openbox", "sway", "Hyprland", "i3", "budgie", "ibus", "fcitx", "at-spi", "xdg-", "tracker-", "localsearch", "evolution-", "ssh-agent", "gpg-agent", "dconf", "login", "sshd" };
    for (auto p : pre) { string s = p; if (s.size() < 3 ? comm == s : starts(comm, p)) return true; }
    return starts(exe, "/usr/libexec/") || starts(exe, "/usr/lib/systemd/") || starts(exe, "/lib/systemd/");
}

// ---------------------------------------------------------------- sampling
struct Sampler {
    struct Seen { u64 started = 0, cpu = 0, io = 0; string key, name, icon; bool system = false; uid_t uid = 0; };
    map<int, Seen> seen; Menu menu; double tick = 0, lastApps = 0; long hz = sysconf(_SC_CLK_TCK), page = sysconf(_SC_PAGESIZE); int cpus = max(1L, sysconf(_SC_NPROCESSORS_ONLN));
    u64 idle0 = 0, all0 = 0; map<string, u64> busy0; u64 dbytes0 = 0, in0 = 0, out0 = 0; double disk0 = 0, net0 = 0; size_t nets0 = 0;
    Nvml nv; vector<string> pci, gpuBusy; bool nvidia = false, others = false; int quiet = 0, pause = 0; double nvLoad = -1, nvTemp = T_NONE;
    map<int, vector<string>> gpuFiles; int gpuAge = 99; map<string, u64> eng0; double engT = 0; string cardName; int batAge = 99; double batT = T_NONE;
    static double now() { return g_get_monotonic_time() / 1e6; }

    void init() {
        menu.load();
        for (auto& c : list("/sys/class/drm")) {
            if (!starts(c, "card") || has(c, "-")) continue; string d = "/sys/class/drm/" + c + "/device"; string v = readStr(d + "/vendor");
            if (v == "0x10de") { nvidia = true; pci.push_back(d); } else others = true;
            if (exists(d + "/gpu_busy_percent")) gpuBusy.push_back(d + "/gpu_busy_percent");
            if (cardName.empty() || v == "0x10de") cardName = v == "0x10de" ? "NVIDIA graphics" : v == "0x8086" ? "Intel graphics" : v == "0x1002" ? "AMD graphics" : v.empty() ? "" : "Graphics chip";
        }
        if (!nvidia && exists("/proc/driver/nvidia/version")) nvidia = true;
    }
    static string sensor(const string& dir, vector<const char*> labels) { // the best matching temperature file of one sensor chip
        string first; for (auto l : labels) for (auto& f : list(dir)) if (starts(f, "temp") && has(f, "_label") && readStr(dir + "/" + f) == l) return dir + "/" + f.substr(0, f.find('_')) + "_input";
        double hot = -1e9; for (auto& f : list(dir)) if (starts(f, "temp") && has(f, "_input")) { double v = readNum(dir + "/" + f, -1e9); if (v > hot) { hot = v; first = dir + "/" + f; } }
        return first;
    }
    static double sane(const string& file) { if (file.empty()) return T_NONE; double c = readNum(file, -1e9) / 1000; return c > 1 && c < 125 ? c : (double)T_NONE; }
    void temps(Snapshot& s) {
        double cpu = T_NONE, gpu = T_NONE;
        for (auto& h : list("/sys/class/hwmon")) {
            string d = "/sys/class/hwmon/" + h, n = readStr(d + "/name");
            if (n == "coretemp" || n == "k10temp" || n == "zenpower" || n == "cpu_thermal" || n == "via_cputemp") cpu = max(cpu, sane(sensor(d, { "Package id 0", "Tdie", "Tctl" })));
            if (n == "amdgpu" || n == "radeon" || n == "nouveau") gpu = max(gpu, sane(sensor(d, { "edge" })));
        }
        if (cpu <= T_NONE) { // no chip sensor: fall back to the thermal zones
            double any = T_NONE;
            for (auto& z : list("/sys/class/thermal")) {
                if (!starts(z, "thermal_zone")) continue; string d = "/sys/class/thermal/" + z, t = readStr(d + "/type"); double c = sane(d + "/temp");
                if (has(t, "cpu") || t == "x86_pkg_temp" || t == "soc_thermal") cpu = max(cpu, c); else if (t == "acpitz") any = max(any, c);
            }
            if (cpu <= T_NONE) cpu = any;
        }
        s.temp[0] = cpu; s.temp[1] = gpu;
        if (nvidia && gpu <= T_NONE) s.temp[1] = nvTemp;
        if (++batAge >= 10) {
            batAge = 0; batT = T_NOBATTERY;
            for (auto& b : list("/sys/class/power_supply")) {
                string d = "/sys/class/power_supply/" + b; if (readStr(d + "/type") != "Battery" || readStr(d + "/scope") == "Device") continue;
                double c = readNum(d + "/temp", -1e9) / 10; batT = max(batT == T_NOBATTERY ? (double)T_NONE : batT, c > -20 && c < 100 && c != 0 ? c : (double)T_NONE);
            }
        }
        s.temp[2] = batT;
    }
    void nvidiaSample(map<int, double>& per) {
        // On laptops with two graphics chips, asking an idle NVIDIA one keeps it awake and costs battery. So Pulse never wakes
        // a sleeping chip, and after a few idle readings it leaves the chip alone for a while.
        for (auto& p : pci) if (readStr(p + "/power/runtime_status") == "suspended") { nvLoad = 0; nvTemp = T_IDLE; quiet = pause = 0; return; }
        if (others && pause > 0) { pause--; nvLoad = 0; nvTemp = T_IDLE; return; }
        if (!nv.open()) { nvLoad = -1; nvTemp = T_NONE; return; }
        nvLoad = nv.load(); nvTemp = nv.temp(); nv.perProcess(per); if (!nv.name.empty()) cardName = nv.name;
        quiet = nvLoad > 0 ? 0 : quiet + 1; if (others && quiet >= 5) { pause = 20; quiet = 4; }
    }
    // Intel and AMD drivers publish how long each program kept each graphics engine busy.
    double drmSample(map<int, double>& per) {
        if (++gpuAge >= 5) {
            gpuAge = 0; gpuFiles.clear();
            for (auto& p : seen) {
                if (p.second.uid != getuid() && getuid()) continue; string d = "/proc/" + std::to_string(p.first);
                for (auto& f : list(d + "/fd")) if (starts(linkOf(d + "/fd/" + f), "/dev/dri/")) gpuFiles[p.first].push_back(d + "/fdinfo/" + f);
            }
        }
        double t = now(), dt = engT ? t - engT : 0; engT = t; map<string, u64> eng; map<string, double> total; bool any = false; std::set<string> clients;
        for (auto& p : gpuFiles) {
            map<string, double> mine;
            for (auto& f : p.second) {
                string s; if (!readFile(f, s)) continue; string id, dev; vector<std::pair<string, u64>> e;
                for (auto& l : lines(s)) {
                    if (starts(l, "drm-client-id:")) id = trim(l.substr(14)); else if (starts(l, "drm-pdev:")) dev = trim(l.substr(9));
                    else if (starts(l, "drm-engine-") && !starts(l, "drm-engine-capacity-") && has(l, " ns")) { size_t c = l.find(':'); e.push_back({ l.substr(11, c - 11), strtoull(l.c_str() + c + 1, 0, 10) }); }
                }
                if (id.empty() || !clients.insert(dev + "/" + id).second) continue; // one client can be open under several numbers
                for (auto& x : e) {
                    any = true; string k = dev + "/" + id + "/" + x.first; eng[k] = x.second; auto o = eng0.find(k);
                    if (o != eng0.end() && x.second >= o->second && dt > 0) { double u = (x.second - o->second) / 1e9 / dt * 100; mine[dev + x.first] += u; total[dev + x.first] += u; }
                }
            }
            for (auto& m : mine) per[p.first] = max(per[p.first], min(100.0, m.second));
        }
        eng0.swap(eng); double best = any ? 0 : -1; for (auto& e : total) best = max(best, min(100.0, e.second)); return best;
    }
    void sample(Snapshot& s, bool withApps) {
        string f; readFile("/proc/stat", f); auto c = words(f.substr(0, f.find('\n'))); u64 all = 0, idle = 0;
        for (size_t i = 1; i < c.size() && i <= 8; i++) { u64 v = strtoull(c[i].c_str(), 0, 10); all += v; if (i == 4 || i == 5) idle += v; }
        if (all0 && all > all0 && idle >= idle0) s.cpu = std::clamp(100.0 * (1 - (double)(idle - idle0) / (all - all0)), 0.0, 100.0);
        all0 = all; idle0 = idle; double sum = 0; int n = 0;
        for (int i = 0; i < cpus; i++) { double k = readNum(fmt("/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", i)); if (k > 0) { sum += k; n++; } } if (n) s.ghz = sum / n / 1e6;

        readFile("/proc/meminfo", f); u64 avail = 0; for (auto& l : lines(f)) { if (starts(l, "MemTotal:")) s.memTotal = strtoull(l.c_str() + 9, 0, 10) << 10; if (starts(l, "MemAvailable:")) avail = strtoull(l.c_str() + 13, 0, 10) << 10; }
        s.memUsed = s.memTotal - min(avail, s.memTotal); s.mem = 100.0 * s.memUsed / max<u64>(1, s.memTotal);

        double t = now(); u64 bytes = 0; map<string, u64> busy;
        if (readFile("/proc/diskstats", f)) for (auto& l : lines(f)) {
            auto w = words(l); if (w.size() < 13 || !exists("/sys/block/" + w[2] + "/device")) continue; // real drives only, not their partitions
            s.diskOk = true; bytes += (strtoull(w[5].c_str(), 0, 10) + strtoull(w[9].c_str(), 0, 10)) * 512; u64 ms = strtoull(w[12].c_str(), 0, 10); busy[w[2]] = ms;
            auto o = busy0.find(w[2]); if (o != busy0.end() && ms >= o->second && t > disk0) s.disk = max(s.disk, min(100.0, (ms - o->second) / 10.0 / (t - disk0)));
        }
        if (disk0 && bytes >= dbytes0 && busy.size() == busy0.size()) s.diskRate = (bytes - dbytes0) / (t - disk0); dbytes0 = bytes; disk0 = t; busy0.swap(busy);

        u64 in = 0, out = 0, ain = 0, aout = 0; size_t nets = 0; readFile("/proc/net/dev", f);
        for (auto& l : lines(f)) {
            size_t k = l.find(':'); if (k == string::npos) continue; string dev = trim(l.substr(0, k)); auto w = words(l.substr(k + 1)); if (dev == "lo" || w.size() < 9) continue;
            u64 i = strtoull(w[0].c_str(), 0, 10), o = strtoull(w[8].c_str(), 0, 10); ain += i; aout += o; if (exists("/sys/class/net/" + dev + "/device")) { in += i; out += o; nets++; }
        }
        if (!nets) { in = ain; out = aout; } t = now();
        if (net0 && nets == nets0 && in >= in0 && out >= out0 && t > net0) { s.netDown = (in - in0) / (t - net0); s.netUp = (out - out0) / (t - net0); }
        in0 = in; out0 = out; nets0 = nets; net0 = t;

        map<int, double> per; double load = drmSample(per); for (auto& g : gpuBusy) load = max(load, readNum(g));
        if (nvidia) { nvidiaSample(per); load = max(load, nvLoad); }
        s.gpuOk = load >= 0; s.gpu = max(0.0, min(100.0, load)); s.gpuName = cardName; temps(s);
        if (withApps) apps(s, per);
    }
    void identify(int pid, Seen& p, const string& comm, int parent) {
        string d = "/proc/" + std::to_string(pid), cmd; struct stat st; p.uid = stat(d.c_str(), &st) ? 0 : st.st_uid; string exe = linkOf(d + "/exe");
        size_t del = exe.find(" (deleted)"); if (del != string::npos) exe.erase(del); // the app was updated while running
        if (pid == 2 || parent == 2) { p.key = "kernel"; p.name = "Linux core"; p.system = true; return; }
        readFile(d + "/cmdline", cmd); vector<string> a; for (size_t i = 0; i < cmd.size();) { size_t e = cmd.find('\0', i); if (e == string::npos) e = cmd.size(); a.push_back(cmd.substr(i, e - i)); i = e + 1; }
        string shown = comm, full = exe.empty() && !a.empty() && a[0][0] == '/' ? words(a[0] + " ")[0] : exe; p.key = full.empty() ? comm : full; const Menu::Entry* m = 0;
        if (Menu::generic(baseOf(full))) { // name a script after the script, not after the language that runs it
            string script; for (size_t i = 1; i < a.size() && i < 6; i++) if (!a[i].empty() && a[i][0] != '-') { script = a[i]; break; }
            string b = baseOf(script); if (!b.empty() && b.size() < 60 && !has(b, " ")) { shown = b; p.key += " " + script; size_t dot = b.rfind('.'); m = menu.find("", dot == string::npos ? b : b.substr(0, dot)); }
        } else { m = menu.find(full, comm); if (!full.empty() && comm.size() >= 15) shown = baseOf(full); } // the kernel cuts names at 15 letters
        p.system = p.uid != getuid() || desktopPart(comm, exe); if (m) { p.name = m->name; p.icon = m->icon; } else p.name = shown;
        if (p.name.empty()) p.name = "Unnamed program"; if (m) p.key = "app " + m->name; if (p.system) p.key += " system";
    }
    void apps(Snapshot& s, map<int, double>& gpu) {
        double t = now(), dt = lastApps ? t - lastApps : 0; lastApps = t; map<int, Seen> next; map<string, AppRow> rows; string f;
        for (auto& e : list("/proc")) {
            if (!isdigit((unsigned char)e[0])) continue; int pid = atoi(e.c_str()); string d = "/proc/" + e; if (!readFile(d + "/stat", f)) continue;
            size_t a = f.find('('), z = f.rfind(')'); if (a == string::npos || z == string::npos) continue; string comm = f.substr(a + 1, z - a - 1); auto w = words(f.substr(z + 1)); if (w.size() < 22) continue;
            int parent = atoi(w[1].c_str()); u64 cpu = strtoull(w[11].c_str(), 0, 10) + strtoull(w[12].c_str(), 0, 10), started = strtoull(w[19].c_str(), 0, 10); s.procs++;
            auto o = seen.find(pid); bool same = o != seen.end() && o->second.started == started; Seen p; if (same) p = o->second;
            // A new program often starts as a copy of its parent, so look again shortly after it appears.
            if (!same || (hz > 0 && upSeconds() - (double)started / hz < 5)) identify(pid, p, comm, parent);
            u64 io = 0; bool ioKnown = false;
            if (!p.system && readFile(d + "/io", f)) for (auto& l : lines(f)) { if (starts(l, "read_bytes:")) { io += strtoull(l.c_str() + 11, 0, 10); ioKnown = true; } if (starts(l, "write_bytes:")) io += strtoull(l.c_str() + 12, 0, 10); }
            auto& r = rows[p.key]; if (r.procs.empty()) { r.key = p.key; r.name = p.name; r.icon = p.icon; r.system = p.system; } r.procs.push_back({ pid, parent, started });
            if (readFile(d + "/statm", f)) { auto m = words(f); if (m.size() > 2) { u64 rss = strtoull(m[1].c_str(), 0, 10), sh = strtoull(m[2].c_str(), 0, 10); r.mem += (rss - min(rss, sh)) * page; } } // memory it shares with others is left out
            if (same && dt > 0) { if (cpu >= o->second.cpu) r.cpu += (double)(cpu - o->second.cpu) / hz / dt / cpus * 100; if (ioKnown && io >= o->second.io) r.io += (io - o->second.io) / dt; }
            r.ioKnown = r.ioKnown || ioKnown; auto g = gpu.find(pid); if (g != gpu.end()) r.gpu += g->second; p.started = started; p.cpu = cpu; p.io = io; next[pid] = p;
        }
        seen.swap(next); for (auto& r : rows) { r.second.cpu = min(100.0, r.second.cpu); r.second.gpu = min(100.0, r.second.gpu); s.apps.push_back(r.second); } s.hasApps = true;
    }
    static double upSeconds() { timespec t; clock_gettime(CLOCK_BOOTTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
};
static void samplerThread() {
    if (nice(5)) {} // stay out of the way of real work
    Sampler sm; sm.init(); { Snapshot first; sm.sample(first, true); } int wait = 400;
    for (;;) {
        { std::unique_lock<std::mutex> l(g_mx); if (g_wake.wait_for(l, std::chrono::milliseconds(wait), [] { return g_quit; })) return; }
        wait = 1000; Snapshot s; sm.sample(s, !g_hidden); { std::lock_guard<std::mutex> l(g_mx); g_shared = s; } g_idle_add(onSnap, 0);
    }
}

// ---------------------------------------------------------------- health check
static const char* PART[] = { "Processor", "Graphics", "Battery" };
static int heat(int part, double c) { return c < (part == 2 ? 40 : 80) ? 0 : c < (part == 2 ? 50 : 90) ? 1 : 2; } // normal, warm, hot
struct Peaks { double v[3]; };
static string onPath(vector<const char*> names) { for (auto n : names) if (char* p = g_find_program_in_path(n)) { g_free(p); return n; } return ""; }

struct Drive { string name; int health = 3; bool spins = false; }; // health: 0 good, 1 early signs, 2 failing, 3 unknown
static vector<Drive> drives(bool* asked) {
    vector<Drive> r; *asked = false; GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, 0, 0); if (!bus) return r;
    GVariant* v = g_dbus_connection_call_sync(bus, "org.freedesktop.UDisks2", "/org/freedesktop/UDisks2", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", 0, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 8000, 0, 0);
    if (v) {
        *asked = true; GVariantIter *objs, *ifs, *props; const char *path, *iface, *key; GVariant* val; g_variant_get(v, "(a{oa{sa{sv}}})", &objs);
        while (g_variant_iter_next(objs, "{&oa{sa{sv}}}", &path, &ifs)) {
            Drive d; bool drive = false, skip = false;
            while (g_variant_iter_next(ifs, "{&sa{sv}}", &iface, &props)) {
                string i = iface; bool supported = true, failing = false; u64 updated = 0; int warn = 0, badSectors = 0;
                while (g_variant_iter_next(props, "{&sv}", &key, &val)) {
                    string k = key; auto b = [&] { return g_variant_is_of_type(val, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(val); };
                    if (i == "org.freedesktop.UDisks2.Drive") {
                        drive = true; if (k == "Model" && g_variant_is_of_type(val, G_VARIANT_TYPE_STRING)) d.name = trim(g_variant_get_string(val, 0));
                        if (k == "RotationRate" && g_variant_is_of_type(val, G_VARIANT_TYPE_INT32)) d.spins = g_variant_get_int32(val) != 0 && g_variant_get_int32(val) != -1;
                        if ((k == "Optical" || k == "Removable" || k == "MediaRemovable") && b()) skip = true;
                    }
                    if (k == "SmartSupported") supported = b(); if (k == "SmartFailing") failing = b();
                    if (k == "SmartUpdated" && g_variant_is_of_type(val, G_VARIANT_TYPE_UINT64)) updated = g_variant_get_uint64(val);
                    if (k == "SmartCriticalWarning" && g_variant_is_container(val)) warn = (int)g_variant_n_children(val);
                    if (k == "SmartNumBadSectors" && g_variant_is_of_type(val, G_VARIANT_TYPE_INT64)) badSectors = (int)min<gint64>(1000000, g_variant_get_int64(val));
                    g_variant_unref(val);
                }
                if ((i == "org.freedesktop.UDisks2.Drive.Ata" && supported && updated) || (i == "org.freedesktop.UDisks2.NVMe.Controller" && updated)) d.health = failing || warn ? 2 : badSectors > 0 ? 1 : 0;
                g_variant_iter_free(props);
            }
            g_variant_iter_free(ifs); if (drive && !skip) r.push_back(d);
        }
        g_variant_iter_free(objs); g_variant_unref(v);
    }
    g_object_unref(bus); return r;
}
// Services that systemd gave up on. Returns false when the system can't be asked.
static bool failedServices(vector<string>& out) {
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, 0, 0); if (!bus) return false; const char* st[] = { "failed", 0 };
    GVariant* v = g_dbus_connection_call_sync(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager", "ListUnitsFiltered", g_variant_new("(^as)", st), G_VARIANT_TYPE("(a(ssssssouso))"), G_DBUS_CALL_FLAGS_NONE, 8000, 0, 0);
    if (v) {
        GVariantIter* it; const char *id, *desc; g_variant_get(v, "(a(ssssssouso))", &it);
        while (g_variant_iter_next(it, "(&s&s" "ssss" "ouso)", &id, &desc, 0, 0, 0, 0, 0, 0, 0, 0)) out.push_back(desc && *desc ? desc : id);
        g_variant_iter_free(it); g_variant_unref(v);
    }
    g_object_unref(bus); return v;
}
// How often the PC started without having been shut down first, in the last two weeks; -1 when there is no record.
static int suddenStops(time_t nowT) {
    string s; if (!readFile("/var/log/wtmp", s) || s.size() < sizeof(utmp)) return -1;
    int n = 0; bool clean = true, sawBoot = false;
    for (size_t i = 0; i + sizeof(utmp) <= s.size(); i += sizeof(utmp)) {
        utmp u; memcpy(&u, s.data() + i, sizeof u); time_t t = (time_t)u.ut_tv.tv_sec;
        if (u.ut_type == RUN_LVL && !strncmp(u.ut_user, "shutdown", 8)) clean = true;
        else if (u.ut_type == BOOT_TIME) { if (!clean && nowT - t < 14 * 86400) n++; clean = false; sawBoot = true; }
    }
    return sawBoot ? n : -1;
}
static bool crashes(map<string, int>& names, time_t nowT) { // from Ubuntu's crash folder or systemd's
    bool known = false; struct stat st;
    for (string dir : { "/var/crash", "/var/lib/systemd/coredump" }) {
        if (access(at(dir).c_str(), R_OK)) continue; known = true;
        for (auto& f : list(dir)) {
            if (stat(at(dir + "/" + f).c_str(), &st) || nowT - st.st_mtime > 14 * 86400) continue; string n;
            if (dir == "/var/crash") { size_t e = f.find(".crash"); if (e == string::npos) continue; n = f.substr(0, f.rfind('.', e - 1)); n = n.substr(n.rfind('_') + 1); }
            else { if (!starts(f, "core.")) continue; n = f.substr(5, f.find('.', 5) - 5); }
            names[n]++;
        }
    }
    return known;
}
static bool kernelLog(int& disk, int& oom) { // needs an account that may read the system log, as the first account on most PCs can
    disk = oom = 0; string id = readStr("/etc/machine-id"); bool can = false;
    for (string d : { "/var/log/journal/", "/run/log/journal/" }) can = can || access((d + id + "/system.journal").c_str(), R_OK) == 0;
    if (!can || id.empty()) return false; const char* av[] = { "timeout", "20", "journalctl", "-q", "--no-pager", "-o", "cat", "-p", "err", "-S", "-14d", "_TRANSPORT=kernel", 0 };
    char* out = 0; int st = 0; bool ok = g_spawn_sync(0, (char**)av, 0, (GSpawnFlags)(G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL), 0, 0, &out, 0, &st, 0) && st == 0;
    if (ok) for (auto& l : lines(out)) { if (has(l, "I/O error, dev ") && !has(l, "dev sr") && !has(l, "dev fd") && !has(l, "dev loop")) disk++; if (has(l, "Out of memory: Killed process")) oom++; }
    g_free(out); return ok;
}
static vector<string> startupApps() {
    std::set<string> r; map<string, string> files; string user = string(g_get_user_config_dir()) + "/autostart";
    for (auto& f : list("/etc/xdg/autostart")) files[f] = "/etc/xdg/autostart/" + f; for (auto& f : list(user)) files[f] = user + "/" + f; // the person's own copy wins
    for (auto& f : files) {
        if (!has(f.first, ".desktop")) continue; GDesktopAppInfo* a = g_desktop_app_info_new_from_filename(f.second.c_str()); if (!a) continue;
        bool off = g_desktop_app_info_get_is_hidden(a) || (g_desktop_app_info_has_key(a, "X-GNOME-Autostart-enabled") && !g_desktop_app_info_get_boolean(a, "X-GNOME-Autostart-enabled"));
        bool part = !starts(f.second, user.c_str()) && (g_desktop_app_info_get_nodisplay(a) || g_desktop_app_info_has_key(a, "OnlyShowIn") || g_desktop_app_info_has_key(a, "X-GNOME-HiddenUnderSystemd")); // a piece of the desktop itself
        if (!off && !part && g_desktop_app_info_get_show_in(a, 0)) r.insert(g_app_info_get_name(G_APP_INFO(a))); g_object_unref(a);
    }
    return vector<string>(r.begin(), r.end());
}
static void healthThread(Snapshot now, double cpuAvg, Peaks peak) {
    vector<HealthItem> v; auto add = [&](int l, string t, string x, string b = "", string a = "") { v.push_back({ l, t, x, a.empty() ? "" : b, a }); }; time_t nowT = time(0);
    const char* unread = "This PC doesn't share this information, so it couldn't be checked.";

    bool asked; auto ds = drives(&asked); if (ds.empty()) add(3, "Drive condition", unread);
    for (auto& d : ds) {
        string who = (d.name.empty() ? "A drive" : d.name) + (d.spins ? " (mechanical hard drive)" : "");
        if (d.health == 2) add(2, "Drive condition", who + " reports that it is failing. Back up your files now, before anything else.");
        else if (d.health == 1) add(1, "Drive condition", who + " has some worn-out spots. Back up your files, and keep an eye on it.");
        else if (d.health == 0) add(0, "Drive condition", who + " reports that it is healthy." + (d.spins ? " Mechanical drives are slow by nature, so swapping it for a solid-state one would speed up the whole PC." : ""));
        else add(3, "Drive condition", who + " doesn't report its condition.");
    }
    int ioErr, oom; bool logOk = kernelLog(ioErr, oom);
    if (!logOk) add(3, "Drive errors", "The system log couldn't be read, so this wasn't checked.");
    else if (ioErr) add(2, "Drive errors", "Linux logged " + plural(ioErr, "read or write error", "read or write errors") + " in the last two weeks. It could be a USB drive or a loose cable, but back up your files to be safe.");
    else add(0, "Drive errors", "None in the last two weeks.");

    string m; readFile("/proc/self/mounts", m); std::set<string> done; string disk = onPath({ "baobab", "filelight", "mate-disk-usage-analyzer", "qdirstat" });
    static const std::set<string> skipFs = { "squashfs", "iso9660", "udf", "overlay", "vfat", "erofs", "fuse.portal" };
    for (auto& l : lines(m)) {
        auto w = words(l); if (w.size() < 3 || !starts(w[0], "/dev/") || starts(w[0], "/dev/loop") || skipFs.count(w[2]) || done.count(w[0])) continue;
        char* un = g_strcompress(w[1].c_str()); string where = un; g_free(un); struct statvfs s; if (starts(where, "/snap/") || starts(where, "/etc/") || statvfs(where.c_str(), &s) || !s.f_blocks || (s.f_flag & ST_RDONLY)) continue; done.insert(w[0]);
        double fr = (double)s.f_bavail * s.f_frsize, tot = (double)s.f_blocks * s.f_frsize, pc = 100 * fr / tot; int lv = pc < 5 ? 2 : pc < 12 ? 1 : 0;
        add(lv, where == "/" ? "Space on the main drive" : "Space on " + (starts(where, "/media/") || starts(where, "/run/media/") || starts(where, "/mnt/") ? baseOf(where) : where), bytesStr(fr) + " free of " + bytesStr(tot) + (lv == 2 ? ". That's nearly full, which slows things down and can block updates." : lv ? ". It's getting tight." : "."), "See what's big", lv ? disk : "");
    }

    auto top = now.apps; std::sort(top.begin(), top.end(), [](const AppRow& a, const AppRow& b) { return a.mem > b.mem; });
    vector<string> names; for (auto& a : top) if (!a.system && names.size() < 3) names.push_back(a.name + " (" + bytesStr((double)a.mem) + ")");
    int ml = now.mem > 92 ? 2 : now.mem > 82 ? 1 : 0; if (oom) ml = max(ml, 1);
    add(ml, "Memory", bytesStr((double)now.memUsed) + " of " + bytesStr((double)now.memTotal) + " in use" + (now.mem > 82 ? ", which is enough to make things sluggish" : "") + "." + (oom ? " Linux had to stop " + plural(oom, "program", "programs") + " in the last two weeks because memory ran out." : "") + (names.empty() ? "" : " Biggest users: " + joinNames(names, 3) + "."));
    std::sort(top.begin(), top.end(), [](const AppRow& a, const AppRow& b) { return a.cpu > b.cpu; });
    add(cpuAvg > 80 ? 1 : 0, "Processor", fmt("%.0f%% busy on average over the last minute.", cpuAvg) + (cpuAvg > 80 && !top.empty() ? " The busiest right now is " + top[0].name + "." : ""));

    int hot = 0; string temps; for (int i = 0; i < 3; i++) if (peak.v[i] > T_NONE) { hot = max(hot, heat(i, peak.v[i])); temps += (temps.empty() ? "" : ", ") + string(PART[i]) + fmt(" %.0f°C", peak.v[i]); }
    if (temps.empty()) add(3, "Temperature", "This PC doesn't share its temperatures.");
    else add(hot, "Temperature", "Highest since Pulse opened: " + temps + "." + (hot == 2 ? " That's too hot. Check that the vents are clear and the fan is spinning." : hot ? " That's on the warm side. Clearing dust from the vents usually helps." : ""));

    for (auto& b : list("/sys/class/power_supply")) {
        string d = "/sys/class/power_supply/" + b; if (readStr(d + "/type") != "Battery" || readStr(d + "/scope") == "Device") continue;
        double full = readNum(d + "/energy_full"), made = readNum(d + "/energy_full_design"); if (full <= 0 || made <= 0) { full = readNum(d + "/charge_full"); made = readNum(d + "/charge_full_design"); }
        if (full <= 0 || made <= 0) { add(3, "Battery wear", "This battery doesn't report its wear."); continue; } double p = min(100.0, 100 * full / made); int l = p < 40 ? 2 : p < 65 ? 1 : 0;
        add(l, "Battery wear", fmt("A full charge now holds about %.0f%% of what it did when new.", p) + (l == 2 ? " It's worn out and worth replacing." : l ? " Expect noticeably shorter battery life." : ""));
    }

    int cut = suddenStops(nowT); if (cut < 0) add(3, "Sudden shutdowns", unread); else if (!cut) add(0, "Sudden shutdowns", "None in the last two weeks.");
    else add(cut > 2 ? 2 : 1, "Sudden shutdowns", "The PC stopped without shutting down properly " + plural(cut, "time", "times") + " in the last two weeks. Holding the power button or a flat battery also counts.");
    map<string, int> cr; if (!crashes(cr, nowT)) add(3, "App crashes", unread); else if (cr.empty()) add(0, "App crashes", "None in the last two weeks.");
    else { int n = 0; string worst; int w = 0; for (auto& c : cr) { n += c.second; if (c.second > w) { w = c.second; worst = c.first; } } add(n >= 5 ? 1 : 0, "App crashes", plural(n, "crash", "crashes") + " in the last two weeks. Most often: " + worst + fmt(" (%d).", w)); }
    vector<string> bad; if (!failedServices(bad)) add(3, "Background services", unread); else add(bad.empty() ? 0 : 1, "Background services", bad.empty() ? "All running as they should." : "Stopped with an error: " + joinNames(bad, 4) + ".");
    auto st = startupApps(); add(st.size() > 8 ? 1 : 0, "Apps that start with the PC", st.empty() ? string("None.") : plural(st.size(), "app", "apps") + ": " + joinNames(st, 6) + "." + (st.size() > 8 ? " Switching some off makes the PC start faster." : ""), "Choose apps", st.empty() ? "" : onPath({ "gnome-session-properties", "cinnamon-settings startup", "mate-session-properties", "gnome-tweaks" }));
    utsname un; uname(&un); bool gone = exists("/lib/modules") && !list("/lib/modules").empty() && !exists(string("/lib/modules/") + un.release), pend = exists("/var/run/reboot-required") || exists("/run/reboot-required") || gone;
    add(pend ? 1 : 0, "Last restart", "Running for " + durStr((u64)Sampler::upSeconds()) + "." + (pend ? " An update is waiting for a restart." : ""));

    std::stable_sort(v.begin(), v.end(), [](const HealthItem& a, const HealthItem& b) { int o[] = { 2, 1, 0, 3 }; return o[a.level] < o[b.level]; });
    { std::lock_guard<std::mutex> l(g_mx); g_healthShared = v; } g_healthBusy = false; g_idle_add(onHealth, 0);
}

// ---------------------------------------------------------------- interface
struct Theme { unsigned bg, card, line, text, sub, hover, accent, btn; };
static const Theme LIGHT = { 0xF5F5F4, 0xFFFFFF, 0xE5E5E4, 0x191919, 0x666666, 0xF2F4F6, 0x257DE0, 0xEDEDEC }, DARK = { 0x101010, 0x191919, 0x2E2E2E, 0xEFEFEF, 0x9C9C9C, 0x222426, 0x338CED, 0x2B2B2B };
static Theme T = LIGHT; static bool g_dark = false; static GtkWidget *win, *area; static GtkApplication* app; static cairo_t* C;
static int tab = 0, sortCol = 1; static bool sortDesc = true; static double scrollY = 0, contentH = 0;
static Snapshot cur; static vector<AppRow> rows; static string selKey, note; static std::deque<double> hist[5]; static vector<HealthItem> health; static bool healthRan = false; static double peak[3] = { T_NONE, T_NONE, T_NONE };
struct Rect { double x, y, w, h; bool in(double a, double b) const { return a >= x && a < x + w && b >= y && b < y + h; } }; struct Hit { Rect r; int id; };
static vector<Hit> hits; static double mx = -1, my = -1, dragOff = -1; static int pressed = 0; static guint noteTimer = 0; static Rect listR = {}, thumbR = {}; static map<string, cairo_surface_t*> icons;
enum { H_TAB = 1, H_COL = 10, H_CLOSE = 20, H_RECHECK, H_REPORT, H_THUMB, H_ROW = 100, H_ACT = 10000 }; enum Font { SMALL, BODY, BOLD, TITLE, BIG };
static void redraw() { if (area) gtk_widget_queue_draw(area); }
static bool over(const Rect& r) { return r.in(mx, my); }
static int hitAt(double x, double y) { for (size_t i = hits.size(); i-- > 0;) if (hits[i].r.in(x, y)) return hits[i].id; return 0; }
static void color(unsigned c, double a = 1) { cairo_set_source_rgba(C, (c >> 16 & 255) / 255.0, (c >> 8 & 255) / 255.0, (c & 255) / 255.0, a); }

static bool wantDark() {
    static int pref = -1; if (pref < 0) { gboolean p = 0; g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &p, NULL); pref = p; } // as the person set it, before loadTheme changes it
    // The shared setting that GNOME, KDE and others publish: 1 means the person prefers dark.
    if (GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, 0, 0)) {
        GVariant* v = g_dbus_connection_call_sync(bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Settings", "Read", g_variant_new("(ss)", "org.freedesktop.appearance", "color-scheme"), G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1500, 0, 0); g_object_unref(bus);
        if (v) { GVariant* x; g_variant_get(v, "(v)", &x); while (g_variant_is_of_type(x, G_VARIANT_TYPE_VARIANT)) { GVariant* y = g_variant_get_variant(x); g_variant_unref(x); x = y; } guint32 n = g_variant_is_of_type(x, G_VARIANT_TYPE_UINT32) ? g_variant_get_uint32(x) : 0; g_variant_unref(x); g_variant_unref(v); if (n) return n == 1; }
    }
    char* name = 0; g_object_get(gtk_settings_get_default(), "gtk-theme-name", &name, NULL); char* low = g_ascii_strdown(name ? name : "", -1); bool d = pref > 0 || strstr(low, "dark"); g_free(low); g_free(name); return d;
}
static void loadTheme() { g_dark = wantDark(); T = g_dark ? DARK : LIGHT; g_object_set(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", (gboolean)g_dark, NULL); redraw(); }

static PangoLayout* layout(const string& s, Font f) {
    static PangoFontDescription* fd[5] = {}; static const double size[] = { 12, 13.5, 13.5, 19, 25 };
    if (!fd[f]) {
        char* name = 0; g_object_get(gtk_settings_get_default(), "gtk-font-name", &name, NULL); PangoFontDescription* sys = pango_font_description_from_string(name ? name : "Sans"); g_free(name);
        fd[f] = pango_font_description_new(); const char* fam = pango_font_description_get_family(sys); pango_font_description_set_family(fd[f], fam ? fam : "Sans"); pango_font_description_free(sys);
        pango_font_description_set_absolute_size(fd[f], size[f] * PANGO_SCALE); pango_font_description_set_weight(fd[f], f >= BOLD ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    }
    PangoLayout* l = pango_cairo_create_layout(C); pango_layout_set_font_description(l, fd[f]); pango_layout_set_text(l, s.c_str(), -1); return l;
}
static double textW(const string& s, Font f) { PangoLayout* l = layout(s, f); int w; pango_layout_get_pixel_size(l, &w, 0); g_object_unref(l); return w; }
static double wrapH(const string& s, Font f, double w) { PangoLayout* l = layout(s, f); pango_layout_set_width(l, (int)(w * PANGO_SCALE)); pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR); int h; pango_layout_get_pixel_size(l, 0, &h); g_object_unref(l); return h; }
// align: 0 left, 1 center, 2 right, 3 wrapped from the top
static void text(const string& s, Rect r, Font f, unsigned c, int align = 0) {
    if (r.w <= 0) return; PangoLayout* l = layout(s, f); pango_layout_set_width(l, (int)(r.w * PANGO_SCALE)); double y = r.y;
    if (align == 3) pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR); else { pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END); pango_layout_set_alignment(l, align == 1 ? PANGO_ALIGN_CENTER : align == 2 ? PANGO_ALIGN_RIGHT : PANGO_ALIGN_LEFT); int h; pango_layout_get_pixel_size(l, 0, &h); y += std::round((r.h - h) / 2); }
    color(c); cairo_move_to(C, r.x, y); pango_cairo_show_layout(C, l); g_object_unref(l);
}
static void box(Rect r, double rad, unsigned c, double a = 1) {
    if (r.w <= 0 || r.h <= 0) return; rad = min(rad, min(r.w, r.h) / 2); cairo_new_sub_path(C); cairo_arc(C, r.x + r.w - rad, r.y + rad, rad, -G_PI_2, 0); cairo_arc(C, r.x + r.w - rad, r.y + r.h - rad, rad, 0, G_PI_2);
    cairo_arc(C, r.x + rad, r.y + r.h - rad, rad, G_PI_2, G_PI); cairo_arc(C, r.x + rad, r.y + rad, rad, G_PI, 1.5 * G_PI); cairo_close_path(C); color(c, a); cairo_fill(C);
}
static void line(double x1, double y1, double x2, double y2, unsigned c, double w = 1, double a = 1) { double o = w == 1 ? 0.5 : 0; bool flat = y1 == y2; cairo_set_line_width(C, w); cairo_move_to(C, x1 + (flat ? 0 : o), y1 + (flat ? o : 0)); cairo_line_to(C, x2 + (flat ? 0 : o), y2 + (flat ? o : 0)); color(c, a); cairo_stroke(C); }
static void dot(double x, double y, double r, unsigned c) { cairo_new_sub_path(C); cairo_arc(C, x, y, r, 0, 2 * G_PI); color(c); cairo_fill(C); }
static void button(Rect r, const string& s, int id, bool primary = false, bool on = true) {
    box(r, 6, primary && on ? (g_dark ? 0x1E6AC6 : 0x1B64BE) : T.btn); if (on && over(r) && dragOff < 0) box(r, 6, primary || g_dark ? 0xFFFFFF : 0, 0.09); text(s, r, BODY, !on ? T.sub : primary ? 0xFFFFFF : T.text, 1); if (on) hits.push_back({ r, id });
}
static void drawIcon(const string& name, double x, double y) {
    int sc = gtk_widget_get_scale_factor(area); string k = name + "@" + std::to_string(sc); auto i = icons.find(k);
    if (i == icons.end()) {
        cairo_surface_t* s = 0; GtkIconTheme* t = gtk_icon_theme_get_default(); GdkPixbuf* p = 0;
        if (!name.empty() && name[0] == '/') p = gdk_pixbuf_new_from_file_at_scale(name.c_str(), 16 * sc, 16 * sc, TRUE, 0); else if (!name.empty()) p = gtk_icon_theme_load_icon_for_scale(t, name.c_str(), 16, sc, GTK_ICON_LOOKUP_FORCE_SIZE, 0);
        if (!p) p = gtk_icon_theme_load_icon_for_scale(t, "application-x-executable", 16, sc, GTK_ICON_LOOKUP_FORCE_SIZE, 0);
        if (p) { s = gdk_cairo_surface_create_from_pixbuf(p, sc, 0); g_object_unref(p); } i = icons.emplace(k, s).first;
    }
    if (i->second) { cairo_set_source_surface(C, i->second, x, y); cairo_paint(C); } else box({ x + 1, y + 1, 14, 14 }, 3, T.sub, 0.4);
}
static void sortRows(bool force) {
    // Keep rows still while the pointer is over the list, so nothing jumps just before a click.
    bool hold = !force && over(listR) && !rows.empty(); map<string, size_t> pos; if (hold) for (size_t i = 0; i < rows.size(); i++) pos[rows[i].key] = i; rows = cur.apps;
    auto val = [](const AppRow& a) { return sortCol == 1 ? a.cpu : sortCol == 2 ? (double)a.mem : sortCol == 3 ? a.io : a.gpu; };
    std::stable_sort(rows.begin(), rows.end(), [&](const AppRow& a, const AppRow& b) {
        if (hold) { auto x = pos.find(a.key), y = pos.find(b.key); return (x == pos.end() ? size_t(-1) : x->second) < (y == pos.end() ? size_t(-1) : y->second); }
        if (sortCol == 0) { int c = g_utf8_collate(a.name.c_str(), b.name.c_str()); return sortDesc ? c < 0 : c > 0; }
        double x = val(a), y = val(b); if (sortCol != 2) { x = std::round(x * 10); y = std::round(y * 10); } if (x != y) return sortDesc ? x > y : x < y; return a.mem > b.mem;
    });
}
static void clampScroll() { scrollY = std::clamp(scrollY, 0.0, max(0.0, contentH - listR.h)); }

static void card(Rect r, int i, const char* label, string value, string detail, bool ok) {
    box(r, 10, T.card); Rect g = { r.x + 14, r.y + 66, r.w - 28, r.h - 100 }; auto& h = hist[i]; int n = (int)h.size(), hov = -1; double top = 100; if (i == 3) { top = 128 * 1024; for (double v : h) top = max(top, v * 1.1); }
    auto X = [&](int k) { return g.x + g.w * (HIST - n + k) / (HIST - 1); }; auto Y = [&](double v) { return g.y + g.h * (1 - min(1.0, v / top)); }; line(g.x, g.y + g.h, g.x + g.w, g.y + g.h, T.line);
    if (ok && n > 1) {
        auto path = [&] { for (int k = 0; k < n; k++) k ? cairo_line_to(C, X(k), Y(h[k])) : cairo_move_to(C, X(k), Y(h[k])); };
        path(); cairo_line_to(C, X(n - 1), g.y + g.h); cairo_line_to(C, X(0), g.y + g.h); color(T.accent, g_dark ? 0.19 : 0.12); cairo_fill(C);
        path(); cairo_set_line_width(C, 2); cairo_set_line_join(C, CAIRO_LINE_JOIN_ROUND); color(T.accent); cairo_stroke(C);
        if (over({ g.x, r.y, g.w + 1, r.h })) { int k = (int)std::lround((mx - g.x) / g.w * (HIST - 1)) - (HIST - n); if (k >= 0 && k < n) { hov = k; line(X(k), g.y, X(k), g.y + g.h, T.sub, 1, 0.5); dot(X(k), Y(h[k]), 6, T.card); dot(X(k), Y(h[k]), 4, T.accent); } }
    }
    if (hov >= 0) { int ago = n - 1 - hov; value = i == 3 ? rateStr(h[hov]) : fmt("%.0f%%", h[hov]); detail = ago ? plural(ago, "second ago", "seconds ago") : "Now"; }
    text(label, { r.x + 14, r.y + 9, r.w - 28, 20 }, BODY, T.sub); text(ok ? value : "–", { r.x + 14, r.y + 28, r.w - 20, 34 }, BIG, T.text); text(ok ? detail : "Not reported by this PC", { r.x + 14, r.y + r.h - 29, r.w - 22, 21 }, SMALL, T.sub);
}
static void drawTemps(Rect r) {
    box(r, 10, T.card); double w = r.w / 3; const char* word[] = { "Normal", "Warm", "Hot" }; unsigned col[] = { 0x0AAC23, 0xFBB315, 0xDC3C3D };
    for (int i = 0; i < 3; i++) {
        double x = r.x + i * w + 14, e = r.x + (i + 1) * w - 6, t = cur.temp[i]; bool ok = t > T_NONE; if (i) line(std::round(r.x + i * w), r.y + 12, std::round(r.x + i * w), r.y + r.h - 12, T.line);
        string v = ok ? fmt("%.0f°C", t) : t == T_IDLE ? "Resting" : "–", d = ok ? string(word[heat(i, t)]) + fmt(", peak %.0f°", peak[i]) : t == T_IDLE ? "Shown while it works" : t == T_NOBATTERY ? "No battery" : "Not shared by this PC";
        text(string(PART[i]) + " temperature", { x, r.y + 8, e - x, 20 }, BODY, T.sub); text(v, { x, r.y + 28, e - x, 27 }, TITLE, T.text); double dx = x + textW(v, TITLE) + 12; if (ok) { dot(dx + 4.5, r.y + 42, 4.5, col[heat(i, t)]); dx += 15; } text(d, { dx, r.y + 29, e - dx, 26 }, SMALL, T.sub);
    }
}
static void scrollbar() {
    thumbR = {}; if (contentH <= listR.h) return; double th = max(30.0, listR.h * listR.h / contentH), y = listR.y + (listR.h - th) * scrollY / (contentH - listR.h);
    thumbR = { listR.x + listR.w - 9, y, 6, th }; Rect grab = { thumbR.x - 4, y, 13, th }; box(thumbR, 3, T.sub, dragOff >= 0 || over(grab) ? 0.8 : 0.45); hits.push_back({ grab, H_THUMB });
}
static void clipList() { cairo_save(C); cairo_rectangle(C, listR.x, listR.y, listR.w, max(0.0, listR.h)); cairo_clip(C); }
static Rect visible(Rect r) { double a = max(r.y, listR.y), b = min(r.y + r.h, listR.y + listR.h); return { r.x, a, r.w, max(0.0, b - a) }; }

static void drawActivity(double W, double H) {
    const double m = 18, y = 62, gap = 10, w = std::floor((W - 2 * m - 4 * gap) / 5), h = 138; auto R = [&](int i) { double x = m + i * (w + gap); return Rect{ x, y, i == 4 ? W - m - x : w, h }; };
    card(R(0), 0, "Processor", fmt("%.0f%%", cur.cpu), (cur.ghz > 0.1 ? fmt("%.1f GHz, ", cur.ghz) : "") + plural(cur.procs, "process", "processes"), true); card(R(1), 1, "Memory", fmt("%.0f%%", cur.mem), bytesStr((double)cur.memUsed) + " of " + bytesStr((double)cur.memTotal), true);
    card(R(2), 2, "Disk", fmt("%.0f%%", cur.disk), rateStr(cur.diskRate), cur.diskOk); card(R(3), 3, "Network", rateStr(cur.netDown + cur.netUp), "↓ " + rateStr(cur.netDown) + "  ↑ " + rateStr(cur.netUp), true); card(R(4), 4, "Graphics", fmt("%.0f%%", cur.gpu), cur.gpuName, cur.gpuOk);
    drawTemps({ m, y + h + gap, W - 2 * m, 62 }); double py = y + h + gap + 62 + gap; Rect pn = { m, py, W - 2 * m, H - m - py }; box(pn, 10, T.card);
    const double hd = 38, ft = 54, rh = 34, cw = 108; listR = { pn.x, pn.y + hd, pn.w, pn.h - hd - ft }; double cx[6]; cx[0] = pn.x + 14; for (int i = 1; i <= 5; i++) cx[i] = pn.x + pn.w - 16 - (5 - i) * cw; const char* names[] = { "App", "Processor", "Memory", "Read + write", "Graphics" };
    for (int i = 0; i < 5; i++) {
        Rect r = { cx[i], pn.y, cx[i + 1] - cx[i], hd }, t = r; if (i) t.w -= 10; bool on = sortCol == i;
        if (on) { bool up = i == 0 ? sortDesc : !sortDesc; double ax = i ? t.x + t.w + 3 : t.x + textW(names[i], BOLD) + 5, ay = r.y + r.h / 2, k = up ? -1.5 : 1.5; cairo_move_to(C, ax, ay - k); cairo_line_to(C, ax + 6, ay - k); cairo_line_to(C, ax + 3, ay + k); cairo_close_path(C); color(T.text); cairo_fill(C); }
        text(names[i], t, on ? BOLD : BODY, on || over(r) ? T.text : T.sub, i ? 2 : 0); hits.push_back({ r, H_COL + i });
    }
    line(pn.x, listR.y - 1, pn.x + pn.w, listR.y - 1, T.line); line(pn.x, listR.y + listR.h, pn.x + pn.w, listR.y + listR.h, T.line);
    contentH = rows.size() * rh; clampScroll(); const AppRow* sel = 0; for (auto& a : rows) if (a.key == selKey) sel = &a; clipList();
    for (int i = max(0, (int)(scrollY / rh)); i < (int)rows.size(); i++) {
        auto& a = rows[i]; double ry = std::round(listR.y + i * rh - scrollY); if (ry >= listR.y + listR.h) break; Rect r = { pn.x, ry, pn.w, rh }, vis = visible(r); bool isSel = &a == sel;
        if (isSel) box(r, 0, T.accent, g_dark ? 0.27 : 0.18); else if (over(vis) && dragOff < 0) box(r, 0, T.hover);
        double share[] = { a.cpu / 60, cur.memTotal ? (double)a.mem / cur.memTotal * 2.5 : 0, a.io / 3e7, a.gpu / 60 }; for (int k = 0; k < 4; k++) if (share[k] > 0.02 && !isSel) box({ cx[k + 1] + 28, ry + 4, cw - 30, rh - 8 }, 4, T.accent, (12 + min(1.0, share[k]) * 95) / 255);
        drawIcon(a.icon, cx[0], ry + 9); text(a.name + (a.procs.size() > 1 ? fmt("  (%d)", (int)a.procs.size()) : ""), { cx[0] + 26, ry, cx[1] - cx[0] - 6, rh }, BODY, T.text);
        string v[] = { a.cpu < 0.05 ? "0%" : fmt("%.1f%%", a.cpu), a.mem ? bytesStr((double)a.mem) : "–", a.ioKnown ? rateStr(a.io) : "–", a.gpu < 0.05 ? "0%" : fmt("%.1f%%", a.gpu) }; bool zero[] = { a.cpu < 0.05, !a.mem, a.io < 1024, a.gpu < 0.05 };
        for (int k = 0; k < 4; k++) text(v[k], { cx[k + 1], ry, cw - 10, rh }, BODY, zero[k] ? T.sub : T.text, 2); hits.push_back({ vis, H_ROW + i });
    }
    scrollbar(); cairo_restore(C); Rect b = { pn.x + pn.w - 124, listR.y + listR.h + 11, 110, 32 }; button(b, "Close app", H_CLOSE, true, sel && !sel->system);
    text(!note.empty() ? note : !sel ? "Pick an app to close it." : sel->system ? sel->name + " is part of the system, so it's best left running." : sel->name + " selected.", { pn.x + 14, listR.y + listR.h, b.x - pn.x - 28, ft }, BODY, T.sub);
}
static void drawHealth(double W, double H) {
    const double m = 18, y = 62, pad = 18, hd = 64; Rect pn = { m, y, W - 2 * m, H - m - y }; box(pn, 10, T.card); int bad = 0, look = 0, na = 0; for (auto& h : health) { bad += h.level == 2; look += h.level == 1; na += h.level == 3; }
    bool busy = g_healthBusy; Rect r1 = { pn.x + pn.w - pad - 112, y + 16, 112, 32 }, r2 = { r1.x - 122, r1.y, 112, 32 }; button(r1, "Check again", H_RECHECK, false, !busy); button(r2, "Save report", H_REPORT, true, !busy && !health.empty());
    string s = busy ? "Checking your PC…" : bad ? plural(bad, "problem", "problems") + " to deal with" + (look ? fmt(", %d worth a look", look) : "") : look ? plural(look, "thing", "things") + " worth a look" : na ? fmt("No problems found, %d not checked", na) : "Everything looks good";
    text(s, { pn.x + pad, y, r2.x - pn.x - pad - 8, hd }, TITLE, T.text); if (!note.empty()) text(note, { pn.x + pad, pn.y + pn.h - 34, pn.w - 2 * pad, 34 }, BODY, T.sub);
    listR = { pn.x, y + hd, pn.w, pn.h - hd - (note.empty() ? 8 : 36) }; line(pn.x, listR.y - 1, pn.x + pn.w, listR.y - 1, T.line); clipList(); unsigned col[] = { 0x0AAC23, 0xFBB315, 0xDC3C3D, T.sub }; const char* word[] = { "Good", "Worth a look", "Problem", "Not available" };
    double total = 0, tl = pn.x + pad + 36, right = pn.x + pn.w - pad - 10; vector<double> hs; for (auto& h : health) { double bw = h.button.empty() ? 0 : textW(h.button, BODY) + 28; hs.push_back(45 + wrapH(h.text, BODY, right - (bw ? bw + 16 : 0) - tl)); total += hs.back(); } contentH = total; clampScroll(); double iy = std::round(listR.y - scrollY);
    for (size_t i = 0; i < health.size(); iy += hs[i], i++) {
        auto& h = health[i]; double ih = hs[i]; if (iy > listR.y + listR.h || iy + ih < listR.y) continue; double bw = h.button.empty() ? 0 : textW(h.button, BODY) + 28, tr = right - (bw ? bw + 16 : 0), ix = pn.x + pad, jy = iy + 14; dot(ix + 10, jy + 10, 10, col[h.level]);
        unsigned ink = h.level == 1 ? 0x191919 : h.level == 3 ? T.card : 0xFFFFFF; cairo_set_line_cap(C, CAIRO_LINE_CAP_ROUND); auto L = [&](double a, double b, double c, double d) { line(ix + a, jy + b, ix + c, jy + d, ink, 2); };
        if (h.level == 0) { L(6, 10.5, 9, 13.5); L(9, 13.5, 14, 7); } else if (h.level == 2) { L(7, 7, 13, 13); L(13, 7, 7, 13); } else if (h.level == 1) { L(10, 5.5, 10, 10.5); L(10, 14, 10, 14.1); } else L(6.5, 10, 13.5, 10); cairo_set_line_cap(C, CAIRO_LINE_CAP_BUTT);
        line(tl, iy + ih - 1, pn.x + pn.w - pad, iy + ih - 1, T.line); text(h.title, { tl, iy + 11, tr - tl, 21 }, BOLD, T.text); double tw = textW(h.title, BOLD) + 10; text(word[h.level], { tl + tw, iy + 11, tr - tl - tw, 21 }, SMALL, T.sub); text(h.text, { tl, iy + 32, tr - tl, ih }, BODY, T.sub, 3);
        if (bw) { Rect br = { right - bw, std::round(iy + ih / 2 - 15), bw, 30 }; button(br, h.button, H_ACT + (int)i); hits.back().r = visible(br); }
    }
    scrollbar(); cairo_restore(C);
}
static gboolean onDraw(GtkWidget* w, cairo_t* cr, gpointer) {
    C = cr; double W = gtk_widget_get_allocated_width(w), H = gtk_widget_get_allocated_height(w); hits.clear(); color(T.bg); cairo_paint(C); const char* n[] = { "Activity", "Health check" }; box({ 18, 14, 232, 34 }, 8, T.btn);
    for (int i = 0; i < 2; i++) { Rect r = { 21.0 + i * 113, 17, 113, 28 }; if (tab == i) box(r, 6, g_dark ? 0x484848 : 0xFFFFFF); text(n[i], r, tab == i ? BOLD : BODY, tab == i || over(r) ? T.text : T.sub, 1); hits.push_back({ r, H_TAB + i }); }
    text("PC on for " + durStr((u64)Sampler::upSeconds()), { 262, 14, W - 282, 34 }, BODY, T.sub, 2); if (tab == 0) drawActivity(W, H); else drawHealth(W, H); C = 0; return TRUE;
}

static void say(const string& s) { note = s; if (noteTimer) g_source_remove(noteTimer); noteTimer = g_timeout_add(8000, [](gpointer) -> gboolean { noteTimer = 0; note.clear(); redraw(); return FALSE; }, 0); redraw(); }
static void runHealth() {
    if (g_healthBusy.exchange(true)) return; healthRan = true; note.clear(); double a = 0; for (double v : hist[0]) a += v; if (!hist[0].empty()) a /= hist[0].size(); std::thread(healthThread, cur, a, Peaks{ { peak[0], peak[1], peak[2] } }).detach(); redraw();
}
static u64 startedAt(int pid) { string f; if (!readFile("/proc/" + std::to_string(pid) + "/stat", f)) return 0; size_t z = f.rfind(')'); if (z == string::npos) return 0; auto w = words(f.substr(z + 1)); return w.size() > 19 ? strtoull(w[19].c_str(), 0, 10) : 0; }
static void closeApp() {
    AppRow a; for (auto& r : rows) if (r.key == selKey) a = r; if (a.key.empty() || a.system) return;
    GtkWidget* d = gtk_message_dialog_new(GTK_WINDOW(win), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE, "Close %s?", a.name.c_str());
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d), "Save your work first, because not every app will ask.\n\nForce it to quit only if it's frozen.");
    gtk_dialog_add_buttons(GTK_DIALOG(d), "Cancel", GTK_RESPONSE_CANCEL, "Force it to quit", 2, "Close it", 1, NULL); gtk_dialog_set_default_response(GTK_DIALOG(d), GTK_RESPONSE_CANCEL); int pick = gtk_dialog_run(GTK_DIALOG(d)); gtk_widget_destroy(d); if (pick != 1 && pick != 2) return;
    std::set<int> mine; for (auto& p : a.procs) mine.insert(p.pid); int ok = 0, fail = 0;
    for (auto& p : a.procs) {
        if (pick == 1 && mine.count(p.parent)) continue; // ask the main program, and let it close its own helpers
        if (startedAt(p.pid) != p.started) continue; // the number may have gone to another program while the question was on screen
        if (!kill(p.pid, pick == 1 ? SIGTERM : SIGKILL)) ok++; else if (errno != ESRCH) fail++;
    }
    say(fail ? "Linux wouldn't let Pulse close " + a.name + "." : !ok ? a.name + " had already closed." : pick == 1 ? "Asked " + a.name + " to close." : a.name + " was stopped.");
}
static void saveReport() {
    const char* dir = g_get_user_special_dir(G_USER_DIRECTORY_DESKTOP); bool desk = dir && g_file_test(dir, G_FILE_TEST_IS_DIR); if (!desk) dir = g_get_home_dir(); time_t now = time(0); tm t; localtime_r(&now, &t); char when[32]; strftime(when, sizeof when, "%Y-%m-%d %H.%M", &t);
    char* os = g_get_os_info("PRETTY_NAME"); utsname un; uname(&un); string cpu, f; readFile("/proc/cpuinfo", f); for (auto& l : lines(f)) if (starts(l, "model name")) { cpu = trim(l.substr(l.find(':') + 1)); break; }
    string o = string("Pulse report, ") + when + "\n\nPC: " + trim(readStr("/sys/class/dmi/id/sys_vendor") + " " + readStr("/sys/class/dmi/id/product_name")) + "\nSystem: " + (os ? os : "Linux") + ", kernel " + un.release + "\nProcessor: " + (cpu.empty() ? un.machine : cpu) + "\nMemory: " + bytesStr((double)cur.memTotal) + "\n" + (cur.gpuName.empty() ? "" : "Graphics: " + cur.gpuName + "\n"); g_free(os);
    o += fmt("\nRight now: processor %.0f%%, memory %.0f%%, disk %s, graphics %s, network ", cur.cpu, cur.mem, cur.diskOk ? fmt("%.0f%%", cur.disk).c_str() : "not reported", cur.gpuOk ? fmt("%.0f%%", cur.gpu).c_str() : "not reported") + rateStr(cur.netDown + cur.netUp) + "\n";
    for (int i = 0; i < 3; i++) { double c = cur.temp[i]; o += string(PART[i]) + " temperature: " + (c > T_NONE ? fmt("%.1f C", c) : c == T_IDLE ? "chip is resting" : c == T_NOBATTERY ? "no battery" : "not shared by this PC") + (peak[i] > T_NONE ? fmt(", highest %.1f C", peak[i]) : "") + "\n"; }
    const char* word[] = { "Good", "Worth a look", "Problem", "Not available" }; o += "\nHEALTH CHECK\n"; for (auto& h : health) o += string("[") + word[h.level] + "] " + h.title + ": " + h.text + "\n"; o += "\nBIGGEST APPS (processor, memory, read + write, graphics)\n";
    auto a = cur.apps; std::sort(a.begin(), a.end(), [](const AppRow& x, const AppRow& y) { return x.mem > y.mem; }); std::stable_sort(a.begin(), a.end(), [](const AppRow& x, const AppRow& y) { return (x.cpu > 2) > (y.cpu > 2); });
    for (size_t i = 0; i < a.size() && i < 25; i++) o += a[i].name + fmt(": %.1f%%, ", a[i].cpu) + bytesStr((double)a[i].mem) + ", " + (a[i].ioKnown ? rateStr(a[i].io) : "unknown") + fmt(", %.1f%%\n", a[i].gpu);
    string name = string("Pulse report ") + when + ".txt"; bool ok = g_file_set_contents((string(dir) + "/" + name).c_str(), o.c_str(), -1, 0); say(ok ? string("Saved to your ") + (desk ? "desktop" : "home folder") + " as “" + name + "”." : "The report couldn't be saved.");
}
static void setTab(int t) { tab = t; scrollY = 0; note.clear(); if (t == 1 && !healthRan) runHealth(); redraw(); }
static void click(int id) {
    if (id == H_TAB || id == H_TAB + 1) setTab(id - H_TAB); else if (id >= H_COL && id < H_COL + 5) { int c = id - H_COL; if (sortCol == c) sortDesc = !sortDesc; else { sortCol = c; sortDesc = true; } scrollY = 0; sortRows(true); }
    else if (id == H_CLOSE) closeApp(); else if (id == H_RECHECK) runHealth(); else if (id == H_REPORT) saveReport(); else if (id >= H_ACT && id - H_ACT < (int)health.size()) { if (!g_spawn_command_line_async(health[id - H_ACT].action.c_str(), 0)) say("That couldn't be opened."); } redraw();
}
static void selectBy(int d) {
    if (tab || rows.empty()) { scrollY += d * 34; redraw(); return; } int i = -1; for (size_t k = 0; k < rows.size(); k++) if (rows[k].key == selKey) i = (int)k; i = std::clamp(i < 0 ? 0 : i + d, 0, (int)rows.size() - 1); selKey = rows[i].key; note.clear();
    if (i * 34 < scrollY) scrollY = i * 34; if ((i + 1) * 34 > scrollY + listR.h) scrollY = (i + 1) * 34 - listR.h; redraw();
}
static gboolean onSnap(gpointer) {
    Snapshot s; { std::lock_guard<std::mutex> l(g_mx); s = g_shared; } if (!s.hasApps) { s.apps = cur.apps; s.procs = cur.procs; } cur = s; double v[] = { s.cpu, s.mem, s.disk, s.netDown + s.netUp, s.gpu };
    for (int i = 0; i < 5; i++) { hist[i].push_back(v[i]); while ((int)hist[i].size() > HIST) hist[i].pop_front(); } for (int i = 0; i < 3; i++) peak[i] = max(peak[i], s.temp[i]); if (tab == 0) sortRows(false); redraw(); return FALSE;
}
static gboolean onHealth(gpointer) { std::lock_guard<std::mutex> l(g_mx); health = g_healthShared; redraw(); return FALSE; }
static gboolean onEvent(GtkWidget*, GdkEvent* e, gpointer) {
    switch (e->type) {
    case GDK_MOTION_NOTIFY: mx = e->motion.x; my = e->motion.y; if (dragOff >= 0 && listR.h > thumbR.h) { scrollY = (my - dragOff - listR.y) * (contentH - listR.h) / (listR.h - thumbR.h); clampScroll(); } redraw(); return TRUE;
    case GDK_LEAVE_NOTIFY: if (dragOff < 0) { mx = my = -1; redraw(); } return TRUE;
    case GDK_BUTTON_PRESS: if (e->button.button != 1) return FALSE; mx = e->button.x; my = e->button.y; pressed = hitAt(mx, my); if (pressed == H_THUMB) dragOff = my - thumbR.y; else if (pressed >= H_ROW && pressed < H_ACT && pressed - H_ROW < (int)rows.size()) { selKey = rows[pressed - H_ROW].key; note.clear(); } redraw(); return TRUE;
    case GDK_BUTTON_RELEASE: { if (e->button.button != 1) return FALSE; int id = hitAt(e->button.x, e->button.y), was = pressed; pressed = 0; dragOff = -1; if (id && id == was) click(id); redraw(); return TRUE; }
    case GDK_SCROLL: { double dx, dy = 0; if (!gdk_event_get_scroll_deltas(e, &dx, &dy)) dy = e->scroll.direction == GDK_SCROLL_DOWN ? 1 : e->scroll.direction == GDK_SCROLL_UP ? -1 : 0; scrollY += dy * 68; clampScroll(); redraw(); return TRUE; }
    default: return FALSE;
    }
}
static gboolean onKey(GtkWidget*, GdkEventKey* e, gpointer) {
    switch (e->keyval) { case GDK_KEY_Tab: setTab(1 - tab); break; case GDK_KEY_Down: selectBy(1); break; case GDK_KEY_Up: selectBy(-1); break; case GDK_KEY_Page_Down: selectBy(10); break; case GDK_KEY_Page_Up: selectBy(-10); break; case GDK_KEY_Delete: if (!tab) closeApp(); break; case GDK_KEY_F5: if (tab) runHealth(); break; default: return FALSE; } return TRUE;
}
#ifdef TESTS
#include "tests.h"
#endif
static void activate(GtkApplication* a, gpointer) {
    if (win) { gtk_window_present(GTK_WINDOW(win)); return; } win = gtk_application_window_new(a); gtk_window_set_title(GTK_WINDOW(win), "Pulse"); gtk_window_set_icon_name(GTK_WINDOW(win), "pulse-monitor"); gtk_window_set_default_size(GTK_WINDOW(win), 964, 720);
    area = gtk_drawing_area_new(); gtk_widget_set_size_request(area, 840, 540); gtk_widget_add_events(area, GDK_POINTER_MOTION_MASK | GDK_LEAVE_NOTIFY_MASK | GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK | GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK); gtk_container_add(GTK_CONTAINER(win), area);
    g_signal_connect(area, "draw", G_CALLBACK(onDraw), 0); g_signal_connect(area, "event", G_CALLBACK(onEvent), 0); g_signal_connect(win, "key-press-event", G_CALLBACK(onKey), 0);
    g_signal_connect(win, "window-state-event", G_CALLBACK(+[](GtkWidget*, GdkEventWindowState* e, gpointer) -> gboolean { g_hidden = e->new_window_state & (GDK_WINDOW_STATE_ICONIFIED | GDK_WINDOW_STATE_WITHDRAWN); return FALSE; }), 0);
    loadTheme(); g_signal_connect(gtk_settings_get_default(), "notify::gtk-theme-name", G_CALLBACK(+[](GObject*, GParamSpec*, gpointer) { loadTheme(); }), 0);
    if (GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, 0, 0)) // kept open, to follow a switch between light and dark while Pulse is running
        g_dbus_connection_signal_subscribe(bus, 0, "org.freedesktop.portal.Settings", "SettingChanged", "/org/freedesktop/portal/desktop", "org.freedesktop.appearance", G_DBUS_SIGNAL_FLAGS_NONE, +[](GDBusConnection*, const char*, const char*, const char*, const char*, GVariant*, gpointer) { loadTheme(); }, 0, 0);
#ifdef TESTS
    if (getenv("PULSE_DEMO")) demo();
#endif
    gtk_widget_show_all(win);
}
int main(int argc, char** argv) {
#ifdef TESTS
    if (argc > 1 && !strcmp(argv[1], "--self-test")) return selfTest();
    bool live = !getenv("PULSE_DEMO");
#else
    const bool live = true;
#endif
    g_set_prgname("pulse-monitor"); g_set_application_name("Pulse"); app = gtk_application_new("io.github.lambosoar_blip.Pulse", G_APPLICATION_FLAGS_NONE); g_signal_connect(app, "activate", G_CALLBACK(activate), 0);
    std::thread t; if (live) g_signal_connect(app, "startup", G_CALLBACK(+[](GApplication*, gpointer p) { *(std::thread*)p = std::thread(samplerThread); }), &t);
    int r = g_application_run(G_APPLICATION(app), argc, argv); { std::lock_guard<std::mutex> l(g_mx); g_quit = true; } g_wake.notify_all(); if (t.joinable()) t.join(); _exit(r); // a health check may still be waiting for an answer; don't hold the app open for it
}
