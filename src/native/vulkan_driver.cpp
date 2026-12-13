// Vulkan driver selection on Android. DXVK needs Vulkan features that Qualcomm's own Adreno drivers often lack
// (robustness2 null descriptors, extended dynamic state, ...), so on Adreno the port loads Mesa's Turnip driver
// shipped in the APK, through libadrenotools (which gets a driver past Android's linker namespaces), and hands its
// vkGetInstanceProcAddr to DXVK (DXVK_VK_GIPA, android/patches/dxvk-android.patch). Turnip is used only if it
// finds the GPU; otherwise, and on other GPUs (Mali, PowerVR, Xclipse), the system driver stays.
// Setting vulkan_driver: auto (default) | system | turnip.
#include "guest.h"

#if defined(__ANDROID__) && defined(FO2RE_ADRENOTOOLS)
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include <unistd.h>

#include <adrenotools/driver.h>
#include <vulkan/vulkan.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "turnip_load.h"

// libadrenotools is built for API 29, where libc exports android_get_device_api_level; libmain targets API 26,
// whose headers only have an inline version, so the Makefile points the symbol here (--defsym).
extern "C" int fo2re_device_api_level() {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get("ro.build.version.sdk", value);
    return atoi(value);
}

namespace native {

namespace {

// Logs the system driver's GPU, for reports from phones where Turnip is not used. DXVK needs Vulkan 1.3: an older
// system driver (Qualcomm's for Adreno 6xx/710 on many phones) cannot run the game, so say that plainly instead of
// letting DXVK fail later with "no adapters found".
// The system driver's GPU and Vulkan version (0 when it has no device); logged.
uint32_t SystemDriverApi(std::string& device) {
    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    auto gipa = lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")) : nullptr;
    if (!gipa) return 0;
    std::string report;
    uint32_t api = 0, version = 0, vendor = 0;
    VkDriverId id{};
    device = ProbeDevice(gipa, "system driver", report, &api, &id, &version, &vendor);
    // ARM's driver below r49 (Mali-G57/G68/G715 with r38 09801000: #10 #36 #7 #15; Mali-G615 with r44 0b001000: black
    // world, then a crash in DxvkUnboundResources without nullDescriptor) draws DXVK 2.x's 3D and textures as garbage,
    // while r49+ is fine. GameActivity's auto mode reads this file at the next
    // start and loads DXVK 1.10 (1.9.2 if that crashed) there (gear menu → System → DXVK = 2 overrides it).
    const bool old_arm = vendor == 0x13b5 && !device.empty() && VK_API_VERSION_MAJOR(version) < 49 &&
                         id != VK_DRIVER_ID_MESA_PANVK;
    if (old_arm && access("dxvk19_failed", F_OK) != 0) {  // DXVK 1.9.2 crashed here before: auto stays on 2.x
        if (FILE* f = fopen("dxvk19_auto", "w")) {
            fprintf(f, "%s driver %08x\n", device.c_str(), version);
            fclose(f);
        }
    } else {
        unlink("dxvk19_auto");
    }
    Log("vulkan: %s", report.c_str());
    return device.empty() ? 0 : api;
}

// Logs the device extensions of the system driver: for drivers below Vulkan 1.3, which DXVK could only use through
// the extensions that became core in 1.2/1.3 (dynamic rendering, synchronization2, timeline semaphores, ...).
void LogSystemExtensions() {
    void* lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    auto gipa = lib ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr")) : nullptr;
    auto create = gipa ? reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance")) : nullptr;
    if (!create) return;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&ci, nullptr, &instance) != VK_SUCCESS) return;
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
    auto exts = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        gipa(instance, "vkEnumerateDeviceExtensionProperties"));
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
    uint32_t count = 1;
    VkPhysicalDevice device = VK_NULL_HANDLE;
    if (enumerate && exts && enumerate(instance, &count, &device) >= 0 && device) {
        uint32_t n = 0;
        exts(device, nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> list(n);
        exts(device, nullptr, &n, list.data());
        std::string line;
        for (uint32_t i = 0; i < n; ++i) {
            line += line.empty() ? "" : " ";
            line += list[i].extensionName;
            if (line.size() > 400 || i + 1 == n) {
                Log("vulkan: system driver extensions: %s", line.c_str());
                line.clear();
            }
        }
    }
    if (destroy) destroy(instance, nullptr);
}

// GameActivity loads DXVK 1.10.3 (FO2RE_DXVK110=1) or 1.9.2 (FO2RE_DXVK19=1) instead of 2.x where the system
// driver has only Vulkan 1.1/1.2; 1.10 is tried first.
bool Dxvk110() { return getenv("FO2RE_DXVK110") != nullptr; }
bool Dxvk19() { return getenv("FO2RE_DXVK19") != nullptr; }
bool DxvkLegacy() { return Dxvk110() || Dxvk19(); }
// A DXVK 1.x run that has not reached frame 300 yet: a 1.10 crash before that makes GameActivity use 1.9 from then on
// (dxvk110_failed); a 1.9 crash turns the automatic choice off for good (dxvk19_failed), so an old Mali that cannot
// run either is not locked out of the game, which only shows DXVK 2's menu.
bool g_dxvk110_pending = false;
bool g_dxvk19_pending = false;

void LogSystemDevice() {
    std::string device;
    uint32_t api = SystemDriverApi(device);
    // main.cpp: less host memory for DXVK on Qualcomm's own driver, whatever route led to it
    if (access("/dev/kgsl-3d0", F_OK) == 0) setenv("FO2RE_QCOM_SYSTEM", "1", 1);
    if (DxvkLegacy()) {
        Log("vulkan: DXVK %s (Vulkan 1.1 build)", Dxvk110() ? "1.10.3" : "1.9.2");
        (Dxvk110() ? g_dxvk110_pending : g_dxvk19_pending) = true;
    }
    if (!device.empty() && api < (DxvkLegacy() ? VK_API_VERSION_1_1 : VK_API_VERSION_1_3)) {
        LogSystemExtensions();
        const bool adreno = access("/dev/kgsl-3d0", F_OK) == 0;
        const bool custom = getenv("FO2RE_CUSTOM_DRIVER") != nullptr;
        char msg[512];
        snprintf(msg, sizeof(msg),
                 "The GPU driver of this phone (%s) supports Vulkan %u.%u, and the game needs Vulkan %s. %s",
                 device.c_str(), VK_API_VERSION_MAJOR(api), VK_API_VERSION_MINOR(api), DxvkLegacy() ? "1.1" : "1.3",
                 custom   ? "The custom GPU driver did not work either (remove it in the launcher's GPU driver screen)."
                 : adreno ? "The bundled Turnip driver did not work on this GPU either."
                          : "A system update may bring a newer driver, or load a custom one (PanVK) in the launcher.");
        StartupFailure(msg);
    }
}

// Loads Turnip through adrenotools (in the libvulkan.so loader it returns, Turnip replaces the system driver) and
// checks that the device really is Turnip: if Turnip itself fails to load, the adrenotools hook quietly falls back
// to the system driver, and a second copy of that driver in the process must not be used.
// Why the test failed: an app may read its own logcat, so the test process's lines (bionic's abort message,
// Mesa's and adrenotools' logs) go to fo2-native.log, where the reports come from.
void LogChildLogcat(pid_t pid) {
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "logcat -d -b main,crash -v tag --pid=%d 2>/dev/null", int(pid));
    FILE* p = popen(cmd, "r");
    if (!p) return;
    char line[512];
    for (int n = 0; n < 80 && fgets(line, sizeof(line), p);) {
        line[strcspn(line, "\n")] = 0;
        if (!*line || strstr(line, "beginning of")) continue;
        Log("vulkan test logcat: %s", line);
        ++n;
    }
    pclose(p);
}

// Tries the driver in a separate process first, so that a driver that crashes or hangs on this phone costs a second
// of startup instead of the game. The process is the probe program (turnip_probe.cpp, shipped as
// libturnipprobe.so) started with exec: a plain fork of the app is no good, because Android's Vulkan loader reports
// GPU stats over Binder when it loads a driver, and libbinder aborts in a forked child (seen on Adreno 710, not on
// every start). Returns true if the probe found a usable device; its report comes back through a pipe.
bool TurnipWorksInChild(const Driver& d) {
    const std::string probe = d.hook_dir + "libturnipprobe.so";
    if (access(probe.c_str(), X_OK) != 0) {
        Log("vulkan: no driver probe program, trying %s in the game process", d.file.c_str());
        return true;
    }
    int fds[2];
    if (pipe(fds) != 0) return true;  // cannot test: try in-process
    const char* argv[] = {probe.c_str(), d.hook_dir.c_str(), d.dir.c_str(), d.file.c_str(), d.custom ? "1" : "0",
                          nullptr};
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return true;
    }
    if (pid == 0) {  // only async-signal-safe calls until exec
        dup2(fds[1], 1);
        close(fds[0]);
        close(fds[1]);
        alarm(5);
        execv(argv[0], const_cast<char* const*>(argv));
        _exit(127);
    }
    close(fds[1]);
    std::string report;
    char buf[256];
    for (int waited = 0; waited < 4000;) {  // a working driver answers in well under a second
        pollfd p = {fds[0], POLLIN, 0};
        int n = poll(&p, 1, 100);
        waited += 100;
        if (n > 0) {
            ssize_t got = read(fds[0], buf, sizeof(buf));
            if (got <= 0) break;  // child closed the pipe: done
            report.append(buf, size_t(got));
        }
    }
    close(fds[0]);
    int status = 0;
    pid_t done = 0;
    for (int i = 0; i < 20 && (done = waitpid(pid, &status, WNOHANG)) == 0; ++i) usleep(50000);
    if (done == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        Log("vulkan: %s test hung", d.file.c_str());
        return false;
    }
    if (!report.empty()) Log("vulkan: %s (test process)", report.c_str());
    if (WIFSIGNALED(status)) {
        Log("vulkan: %s test crashed (signal %d)", d.file.c_str(), WTERMSIG(status));
        LogChildLogcat(pid);
        return false;
    }
    bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!ok) LogChildLogcat(pid);
    return ok;
}

// The GPU's model from KGSL ("Adreno840v2"), or "" where the file is missing or not readable.
std::string GpuModel() {
    char buf[64] = {};
    if (FILE* f = fopen("/sys/class/kgsl/kgsl-3d0/gpu_model", "r")) {
        if (!fgets(buf, sizeof(buf), f)) buf[0] = 0;
        fclose(f);
    }
    buf[strcspn(buf, "\r\n")] = 0;
    return buf;
}

// Crash guard (working directory = the app's files folder): while a Turnip run has not yet reached
// VulkanDriverConfirm, a crash (the crash handler calls VulkanDriverCrashed) writes turnip_failed, and auto mode then
// uses the system driver for this build, unless that driver cannot run the game anyway (Vulkan < 1.3: nothing to
// lose by trying Turnip again). Quitting, being closed from the launcher or killed by the system is no failure: it
// used to count as one and locked phones whose only usable driver is Turnip out of the game. vulkan_driver = turnip
// forces Turnip. A failed test in the child process is not recorded: it costs a second and is retried at every start.
constexpr const char* kFailed = "turnip_failed";
constexpr const char* kBuild = __DATE__ " " __TIME__;  // a failure recorded by another build is retried
bool g_turnip_pending = false;

// The recorded reason if Turnip failed with this build, "" otherwise.
std::string FailedBefore() {
    FILE* f = fopen(kFailed, "r");
    if (!f) return "";
    char build[64] = {}, reason[256] = {};
    fgets(build, sizeof(build), f);
    fgets(reason, sizeof(reason), f);
    fclose(f);
    build[strcspn(build, "\n")] = 0;
    reason[strcspn(reason, "\n")] = 0;
    if (strcmp(build, kBuild) != 0) return "";
    return reason[0] ? reason : "unknown";
}

}  // namespace

void VulkanDriverAbandon() { g_turnip_pending = false; }

void VulkanDriverConfirm() {
    g_dxvk110_pending = false;
    g_dxvk19_pending = false;
    if (!g_turnip_pending) return;
    g_turnip_pending = false;
    Log("vulkan: Turnip startup ok");
}

// From the crash handler: only open/write/close.
void VulkanDriverCrashed() {
    if (g_dxvk110_pending) {  // async-signal context: only open/close
        int f = open("dxvk110_failed", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f >= 0) close(f);
    }
    if (g_dxvk19_pending) {  // async-signal context: only open/write/unlink
        unlink("dxvk19_auto");
        int f = open("dxvk19_failed", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (f >= 0) close(f);
    }
    if (!g_turnip_pending) return;
    int fd = open(kFailed, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    static const char reason[] = "\nthe game crashed during startup on Turnip (see fo2-native.prev.log)\n";
    (void)!write(fd, kBuild, strlen(kBuild));
    (void)!write(fd, reason, sizeof(reason) - 1);
    close(fd);
}

void SelectVulkanDriver() {
    const std::string mode = Setting("vulkan_driver", "auto");
    const bool adreno = access("/dev/kgsl-3d0", F_OK) == 0;  // Qualcomm's GPU kernel driver
    // The user's driver from the launcher (Turnip, or PanVK on a Mali) is tried on any GPU; the bundled Turnip only on Adreno.
    const char* custom = getenv("FO2RE_CUSTOM_DRIVER");
    if (custom && access(custom, R_OK) != 0) custom = nullptr;
    if (mode == "system" || (mode == "auto" && !adreno && !custom)) {
        LogSystemDevice();
        return;
    }
    unlink("turnip_pending");  // left by older builds
    if (mode == "turnip") {
        unlink(kFailed);
    } else if (std::string why = FailedBefore(); !why.empty()) {
        Log("vulkan: Turnip failed here before: %s", why.c_str());
        std::string device;
        // Adreno 8xx: Qualcomm's driver reports Vulkan 1.3 but cannot run DXVK (see below), so a Turnip failure must
        // not lock these phones onto it: Turnip is tried again at every start.
        const bool system_unusable = GpuModel().rfind("Adreno8", 0) == 0;
        if (!system_unusable && SystemDriverApi(device) >= VK_API_VERSION_1_3) {
            Log("vulkan: using the system driver (vulkan_driver = turnip forces Turnip)");
            setenv("FO2RE_QCOM_SYSTEM", "1", 1);  // main.cpp: less host memory for DXVK on Qualcomm's driver
            return;
        }
        Log("vulkan: the system driver cannot run the game, trying Turnip again");
    }
    // Adreno 8xx: Qualcomm's driver fails DXVK's first host-visible allocation there (Adreno 825/830/840 logs:
    // a black screen), while Turnip from Mesa 26.3 knows these GPUs; so Turnip is tried first like elsewhere.
    const std::string model = GpuModel();
    if (!model.empty()) Log("vulkan: GPU %s", model.c_str());
    // Adreno 825 runs on Turnip's Adreno 829 entry, Adreno 810 on its own entry with the KGSL chip id added (port
    // patches in Mesa 26.3); GMEM rendering is reported broken on both in community Turnip builds, so they draw in
    // system memory (slower, but correct).
    // All Adreno 8xx: Mesa 26.2/26.3's GMEM path on them is young (reports of broken graphics on an Adreno 830).
    // turnip_debug in fo2re.ini, on any Adreno: 0 = none (8xx: GMEM again, faster; fine on an Adreno 840, #8);
    // noubwc = no compression (screen recordings and screenshots of Turnip's frames showed garbage, #31; costs GPU).
    const bool a8xx = model.rfind("Adreno8", 0) == 0;
    // 8xx noubwc: full-screen noise on an Adreno 830. Adreno 840 renders fine in GMEM (#8) and sysmem cost it ~30%
    // of its fps (#50), so it keeps only noubwc.
    const bool a840 = model.rfind("Adreno840", 0) == 0;
    std::string td = Setting("turnip_debug", a840 ? "noubwc" : a8xx ? "sysmem,noubwc" : "");
    if (!td.empty() && td != "0") setenv("TU_DEBUG", td.c_str(), 0);
    if (getenv("TU_DEBUG")) Log("vulkan: %s: Turnip with TU_DEBUG=%s", model.c_str(), getenv("TU_DEBUG"));
    // Adreno 7xx: black bars/lines in the picture and flicker in screen recordings (Adreno 740: #31 #45): Turnip's UBWC flag hint fixes that, as on the Windows emulators. turnip_features in
    // fo2re.ini sets FD_DEV_FEATURES ("0" = none).
    const bool a7xx = model.rfind("Adreno7", 0) == 0;
    const std::string fd = Setting("turnip_features", a7xx ? "enable_tp_ubwc_flag_hint=1" : "");
    if (!fd.empty() && fd != "0") {
        setenv("FD_DEV_FEATURES", fd.c_str(), 0);
        Log("vulkan: %s: Turnip with FD_DEV_FEATURES=%s", model.c_str(), getenv("FD_DEV_FEATURES"));
    }
    const char* libdir = getenv("FO2RE_NATIVE_LIB_DIR");  // set by GameActivity: the APK's extracted libraries
    if (!libdir) {
        LogSystemDevice();
        return;
    }
    const std::string hooks = std::string(libdir) + "/";
    // The user's own driver (SetupActivity copies it from files/driver/), then the tested Turnip release, then the
    // newer Mesa for the GPUs the release does not know (Adreno 710/720).
    std::vector<Driver> drivers;
    if (custom) {
        std::string path = custom;
        size_t slash = path.rfind('/');
        drivers.push_back({hooks, path.substr(0, slash + 1), path.substr(slash + 1), true});
    }
    // Adreno 8xx: Mr. Purple's Turnip T30 (Mesa 26.3 with A8xx fixes; players reported our own builds drawing noise
    // on Adreno 825/830 and T30 running fine) first, then the newer Mesa.
    const bool a8 = model.rfind("Adreno8", 0) == 0;
    const char* order_a8[] = {"libvulkan_purple.so", "libvulkan_freedreno_next.so", "libvulkan_freedreno.so"};
    const char* order[] = {"libvulkan_freedreno.so", "libvulkan_freedreno_next.so"};
    for (const char* file : a8 ? std::vector<const char*>(order_a8, order_a8 + 3) : std::vector<const char*>(order, order + 2)) {
        if (adreno && access((hooks + file).c_str(), F_OK) == 0) drivers.push_back({hooks, hooks, file, false});
    }
    PFN_vkGetInstanceProcAddr gipa = nullptr;
    std::string device;
    for (const Driver& d : drivers) {
        if (!TurnipWorksInChild(d)) continue;
        std::string report;
        gipa = LoadTurnip(d, device, report);
        Log("vulkan: %s (%s)", report.c_str(), d.custom ? "the user's driver" : d.file.c_str());
        break;  // a second driver in this process after a failed load is not worth the risk
    }
    if (!gipa) {
        Log("vulkan: no usable Turnip, using the system driver");
        LogSystemDevice();
        return;
    }
    char hex[32];
    snprintf(hex, sizeof(hex), "%llx", (unsigned long long)reinterpret_cast<uintptr_t>(gipa));
    setenv("DXVK_VK_GIPA", hex, 1);
    Log("vulkan: using %s", device.c_str());
    g_turnip_pending = true;
}

}  // namespace native

#else

namespace native {

void SelectVulkanDriver() {}
void VulkanDriverConfirm() {}
void VulkanDriverAbandon() {}
void VulkanDriverCrashed() {}

}  // namespace native

#endif
