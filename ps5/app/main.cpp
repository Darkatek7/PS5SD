// Adapted from PS5LM (github.com/cobanov/PS5LM, GPL-3.0)
//
// PS5SD native app: stable-diffusion.cpp on the PS5's GPU through RADV
// (ggml-vulkan), with its state on the TV drawn by ps5-homebrew-ui through
// ps5-opengl.
//
// A title gets the console's direct memory (12 GiB) where a payload gets none,
// and RADV turns it into Vulkan device memory, so the whole model sits on the
// GPU. The app runs stable-diffusion.cpp's HTTP server (sd_server() from
// sd-server-lib, patches/sdcpp/0050-0054) on port 7860: the OpenAI and A1111
// image APIs, sd.cpp's own, the web UI (ps5/webui) at / and the gallery of
// /data/PS5SD/outputs. /data/PS5SD/model.txt names the model: an entry of the
// library (models.hpp: a checkpoint in /data/PS5SD/models or a preset in
// /data/PS5SD/presets) or a checkpoint's path; more of sd-server's arguments
// come from /data/PS5SD/server-args.txt (one a line). The app's own routes,
// /ps5sd/v1/app/models (list) and /ps5sd/v1/app/models/active (switch), are
// answered here (sd_app_request), and so are the model downloader's
// (downloader.hpp: the catalog, the download queue, Hugging Face search),
// which runs on threads of its own. The server runs on its own thread and stays
// up across a model switch: a worker with a 16 MiB stack loads each model into
// it (sd_server_load, patches/sdcpp/0078). The main thread draws the screen and
// waits for /data/PS5SD/quit, which stops the server before the title ends.
//
// PS5SD_ONESHOT=1 in /data/PS5SD/env.txt makes one image instead ("hello
// sd"): the model from model.txt, any of sd-cli's arguments that gen_args.cpp
// knows from /data/PS5SD/app-args.txt (one a line), the PNG to
// /data/PS5SD/outputs/<time>.png. The app logs to /data/PS5SD/app.log.
//
// Built with PS5SD_NO_DISPLAY (scripts/build-app.sh with PS5SD_DISPLAY=0, or
// when the ps5-opengl SDK is not available), the app has no screen: no
// ps5-opengl, no ps5-homebrew-ui. Each phase then goes to app.log, the kernel
// log (klogsrv) and a system notification, and the sampling progress to a
// notification every quarter of the steps. The main thread only waits for
// /data/PS5SD/quit.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <cerrno>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "app_status.hpp"
#include "console_stats.hpp"
#include "gen_args.hpp"
#include "ggml-backend.h"
#include "ggml-vulkan.h"
#include "download_core.hpp"
#include "gallery_labels.hpp"
#include "prompt_tags.hpp"
#include "prompt_books.hpp"
#include "prompt_expand.hpp"
#include "prompt_history.hpp"
#include "downloader.hpp"
#include "https_client.hpp"
#include "upload.hpp"
#include "pwa.hpp"
#include "storage.hpp"
#include "usb_copy.hpp"
#include "model_move.hpp"
#include <filesystem>
#include <system_error>
#include "lora_info.hpp"
#include "models.hpp"
#include "json.hpp"
#include "mem_fit.hpp"
#include "server_hooks.h"
#include "stable-diffusion.h"
#include "version.hpp"

// patches/sdcpp/0065 (server_activity.h): the WARN and ERROR lines sd.cpp logged
// since begin(), read back as a reason; here for a model that does not load.
void        sd_server_failure_log_begin();
std::string sd_server_failure_reason(const std::string & fallback);

#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>

#ifndef PS5SD_NO_DISPLAY
#include "display.hpp"
#include "gfx/renderer.hpp"
#include "pad_input.hpp"
#include "status_view.hpp"
#endif

// sd.cpp's copy of stb_image_write (it takes a PNG text chunk); the library
// itself does not compile one, so the app does, privately.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include "stb_image_write.h"

// ---- Vulkan without a loader ----------------------------------------------------
// RADV is linked in whole, and ggml-vulkan's dispatcher starts from
// vkGetInstanceProcAddr, which the ICD entry point answers for every command.
// The few commands ggml calls by name go to Mesa's common implementations,
// which dispatch through the object's own table.
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char * name);
extern "C" PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char * name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}
extern "C" PFN_vkVoidFunction vk_common_GetDeviceProcAddr(VkDevice device, const char * name);
extern "C" void vk_common_GetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 * features);
extern "C" void vk_common_CmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t n,
                                        const VkBufferCopy * regions);
extern "C" PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char * name) {
    return vk_common_GetDeviceProcAddr(device, name);
}
extern "C" void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 * features) {
    vk_common_GetPhysicalDeviceFeatures2(dev, features);
}
extern "C" void vkCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t n,
                                const VkBufferCopy * regions) {
    vk_common_CmdCopyBuffer(cmd, src, dst, n, regions);
}

extern "C" {
// AGC's GPU suspend point (RADV imports it too, so the AGC stubs have it).
int32_t sceAgcSuspendPoint(void);
int sceSystemServiceHideSplashScreen(void);
int sceKernelSendNotificationRequest(uint32_t device, void * request, size_t size, int blocking);
int sceKernelUsleep(uint32_t microseconds);
int sceSystemServiceLoadExec(const char * path, const char * const * args);
int sceKernelDebugOutText(int channel, const char * text);
#ifdef PS5SD_NO_DISPLAY
int sceVideoOutOpen(int32_t user_id, int32_t bus_type, int32_t index, const void * param);
#endif
// sd-server-lib (patches/sdcpp/0050, 0078): serves until sd_server_terminate();
// sd_server_load() loads another model (or none: --standby) while it serves.
int  sd_server(int argc, char ** argv);
int  sd_server_load(int argc, char ** argv);
void sd_server_terminate(void);
// patches/sdcpp/0060 (auth.h): the key every request needs; "" for none.
void sd_server_set_api_key(const char * key);
// patches/sdcpp/0063 (runtime.h): the defaults of API requests, set at run time; -1 or "" for not set.
void sd_server_set_request_defaults(int steps, float cfg, const char * sampler, const char * scheduler, int width, int height);
// patches/sdcpp/0079 (events.h): the model's state for the event stream's model event.
void sd_server_set_model_state(const char * json);
// patches/sdcpp/0069 (runtime.h): the loaded preset's CLIP skip (-1 for none), its prompt starters and its name
// (into each saved PNG); "" for none.
void sd_server_set_preset_extras(int clip_skip, const char * prompt_starter, const char * negative_starter,
                                 const char * preset_name);
// patches/sdcpp/0091 (main.cpp): the jobs queued or generating; a move of the models waits for none.
int sd_server_jobs_pending(void);
}

namespace {

using namespace ps5sd;

constexpr const char * kDir     = "/data/PS5SD";
constexpr const char * kLog     = "/data/PS5SD/app.log";
constexpr const char * kArgs    = "/data/PS5SD/app-args.txt";
constexpr const char * kServerArgs = "/data/PS5SD/server-args.txt";
constexpr const char * kModel   = "/data/PS5SD/model.txt";
constexpr const char * kEnv     = "/data/PS5SD/env.txt";  // driver and ggml switches, for measuring
constexpr const char * kQuit    = "/data/PS5SD/quit";
constexpr const char * kSettings = "/data/PS5SD/settings.json";  // GET/POST settings (AppSettings)
constexpr const char * kApiKey  = "/data/PS5SD/api-key.txt";  // the API key, one line; no file: no key
constexpr const char * kDocs    = "/app0/docs";  // the Help tab's docs (scripts/build-app.sh)
constexpr const char * kOutputs = "/data/PS5SD/outputs";
constexpr const char * kEmbeddings = "/data/PS5SD/embeddings";
constexpr const char * kUpscalers = "/data/PS5SD/upscalers";  // ESRGAN models: hires fix and the Upscale button
constexpr const char * kStorage = "/data/PS5SD/storage.txt";  // the drives that hold the models and the LoRAs (storage.hpp)
constexpr const char * kPresets = "/data/PS5SD/presets";
constexpr const char * kTags    = "/data/PS5SD/tags";  // tag files for the prompt's completion
constexpr const char * kPrompts = "/data/PS5SD/prompts.json";  // the web UI's prompt history
constexpr const char * kPromptBooks = "/data/PS5SD/promptbooks.json";  // the web UI's prompt collections
#ifndef PS5SD_NO_DISPLAY
constexpr const char * kFont    = "/app0/assets/fonts/dejavu-sans-mono.huifont";
#endif
constexpr double       kGiB     = 1073741824.0;
constexpr int          kPort    = 7860;  // sd-server's listen port unless server-args.txt names one
constexpr int          kStopWaitSeconds = 120;  // how long a quit waits for the server to stop
constexpr int          kSwitchWaitSeconds = 600;  // how long a client that asked for a model waits for it

AppStatus g_status;
ConsoleStats g_console;  // the temperature, power, fan and load (console_stats.hpp)

// Where the models and the LoRAs are: <root>/models and <root>/loras, each root /data/PS5SD or
// /mnt/<drive>/PS5SD after a move (storage.txt, model_move.hpp). The two can be on different drives.
// Read at the start and changed only by a move, while the server has no model loaded. g_models_there
// and g_loras_there are false while that kind's drive is not mounted: its list is empty then, and
// nothing is written there.
std::mutex        g_root_mutex;
std::string       g_models_drive = "console";
std::string       g_loras_drive  = "console";
std::string       g_models_dir   = "/data/PS5SD/models";
std::string       g_loras_dir    = "/data/PS5SD/loras";
std::atomic<bool> g_models_there{ true };
std::atomic<bool> g_loras_there{ true };

std::string models_dir() {
    std::lock_guard<std::mutex> lock(g_root_mutex);
    return g_models_dir;
}

std::string loras_dir() {
    std::lock_guard<std::mutex> lock(g_root_mutex);
    return g_loras_dir;
}

// The drives of both, read together.
StorageDrives storage_drives_now() {
    std::lock_guard<std::mutex> lock(g_root_mutex);
    return StorageDrives{ g_models_drive, g_loras_drive };
}

// The model library as it is now (a copy: a move may change the root meanwhile).
ModelLibrary library() {
    return ModelLibrary{ models_dir(), kPresets };
}

// The names and tags of the gallery's files (gallery_labels.hpp).
GalleryLabels g_labels{ kOutputs };
// The last 50 prompts of the web UI (prompt_history.hpp).
PromptHistory g_prompts{ kPrompts };
// The prompt collections of the web UI (prompt_books.hpp).
PromptBooks g_books{ kPromptBooks };

// The copier of the gallery to a USB drive (usb_copy.hpp), made on first use
// and never destroyed: its thread ends on request_stop, and the title ends
// without waiting for it.
GalleryCopier & gallery_copier() {
    static GalleryCopier * copier = new GalleryCopier(kOutputs, "/mnt", [](std::string & error) -> std::unique_ptr<CopySink> {
        auto ftp = std::make_unique<FtpSink>();
        if (ftp->open(error)) {
            return ftp;
        }
        // not ftpsrv: the title writes the files itself (slow after 1.4 GB, but a picture is small)
        std::printf("ps5sd: usb copy: %s; the app writes the files itself\n", error.c_str());
        error.clear();
        return std::make_unique<LocalSink>();
    });
    return *copier;
}

// GET storage: the console's room, what the app's folders use (kept for 30 s:
// walking the gallery takes a while) and the USB drives that are mounted.
// The free space comes from ftpsrv (AVBL): the title's own statvfs answers
// 64 GiB with 16 GiB free for every path.
std::string storage_info_json() {
    static SizeCache cache(30);
    const auto       now = std::chrono::steady_clock::now();
    StorageInfo      s;
    std::string      error;
    uint64_t         free_bytes = 0;
    if (ftp_free_space(s.console_path, free_bytes, error)) {
        s.console_free = static_cast<int64_t>(free_bytes);
    } else {
        std::printf("ps5sd: storage: no free space from ftpsrv: %s\n", error.c_str());
    }
    // by path: after a move the folders are others
    const std::string models = models_dir(), loras = loras_dir();
    s.models    = cache.get("models:" + models, now, [&] { return dir_bytes(models); });
    s.loras     = cache.get("loras:" + loras, now, [&] { return dir_bytes(loras); });
    s.gallery   = cache.get("gallery", now, [] { return dir_bytes(kOutputs); });
    s.upscalers = cache.get("upscalers", now, [] { return dir_bytes(kUpscalers); });
    s.presets   = cache.get("presets", now, [] { return dir_bytes(kPresets); });
    s.usb       = usb_drives("/mnt");
    for (UsbDrive & d : s.usb) {
        if (s.console_free >= 0 && ftp_free_space(d.path, free_bytes, error)) {
            d.free_bytes = static_cast<int64_t>(free_bytes);
        }
    }
    // every place models and LoRAs can be: the console, extended storage and USB drives
    s.drives = storage_drives("/mnt", s.console_path);
    for (StorageDrive & d : s.drives) {
        if (d.id == "console") {
            d.free_bytes = s.console_free;
        } else if (s.console_free >= 0 && ftp_free_space(d.path, free_bytes, error)) {
            d.free_bytes = static_cast<int64_t>(free_bytes);
        }
        d.has = kinds_with_files(drive_root(d.id));  // the live folders, or a copy (a backup) to load back
    }
    const StorageDrives on = storage_drives_now();
    s.models_drive = on.models;
    s.models_path  = drive_root(on.models);
    s.models_there = drive_there("/mnt", on.models);
    s.loras_drive  = on.loras;
    s.loras_path   = drive_root(on.loras);
    s.loras_there  = drive_there("/mnt", on.loras);
    const bool models_changed = s.models_there != g_models_there.exchange(s.models_there);
    const bool loras_changed  = s.loras_there != g_loras_there.exchange(s.loras_there);
    if (models_changed || loras_changed) {
        // a drive came or went: the downloads of that kind go on or wait
        if (models_changed) {
            std::printf("ps5sd: the drive %s %s\n", on.models.c_str(), s.models_there ? "is there again" : "is gone");
        }
        if (loras_changed && (on.loras != on.models || !models_changed)) {
            std::printf("ps5sd: the drive %s %s\n", on.loras.c_str(), s.loras_there ? "is there again" : "is gone");
        }
        // as they are now: a move may have switched them
        downloader_set_roots(models_dir(), loras_dir(), s.models_there, s.loras_there);
    }
    return storage_json(s);
}

// ---- Models and LoRAs on another drive (model_move.hpp) ----------------------------------

// Sets where the models and the LoRAs are, for the routes, the library and the downloader. A
// download waits while the drive of its kind is not there.
void set_storage_root(const StorageDrives & on) {
    const std::string models = drive_root(on.models) + "/models", loras = drive_root(on.loras) + "/loras";
    const bool        models_there = drive_there("/mnt", on.models), loras_there = drive_there("/mnt", on.loras);
    {
        std::lock_guard<std::mutex> lock(g_root_mutex);
        g_models_drive = on.models;
        g_loras_drive  = on.loras;
        g_models_dir   = models;
        g_loras_dir    = loras;
    }
    g_models_there = models_there;
    g_loras_there  = loras_there;
    downloader_set_roots(models, loras, models_there, loras_there);
}

// The worker loads no model while this is set: a move of the models runs.
std::atomic<bool> g_hold_standby{ false };

// GET icon.png: the title's icon, as the title carries it.
constexpr const char * kIcon = "/app0/sce_sys/icon0.png";

// The tags the prompt fields suggest, from the files in kTags (prompt_tags.hpp).
TagIndex g_tags{ kTags };
std::mutex         g_settings_mutex;  // the HTTP threads read and change g_settings
AppSettings        g_settings;
std::mutex         g_key_mutex;  // the HTTP threads read and change g_api_key
std::string        g_api_key;

// The server's life, for the quit request: started just before sd_server() is
// called, done once it has returned (its HTTP threads and its job worker have
// ended, the model is freed). The worker is busy until then.
std::atomic<bool> g_server_started{false};
std::atomic<bool> g_server_done{false};
std::atomic<bool> g_worker_busy{false};
std::atomic<int>  g_server_port{kPort};
// For the memory hint (mem_fit.hpp): the models loaded since PS5SD started, the largest
// width x height that worked since the last one loaded, and the size of the request running.
std::atomic<int>     g_model_loads{0};
std::atomic<int64_t> g_largest_ok{0};
std::atomic<int64_t> g_job_size{0};
std::atomic<bool> g_quit_requested{false};
std::atomic<bool> g_quit_file{false};  // kQuit seen by watch_quit_file()

// A model switch: asked for by POST /ps5sd/v1/app/models/active (pending),
// taken up by the worker, which loads the new model into the running server,
// and over once it is ready or has failed (switching). g_switch_cv wakes the
// worker for a switch, a quit and the server's end.
std::atomic<bool>       g_switch_pending{false};
std::atomic<bool>       g_switching{false};
std::mutex              g_switch_mutex;
std::condition_variable g_switch_cv;
// The server runs without a model (sd_server_load --standby, patches/sdcpp/0078).
std::atomic<bool> g_standby{false};

// The id of the model the server has ready ("" while it loads), and of the
// last one that came up, to go back to when a switch fails.
std::mutex  g_model_mutex;
std::string g_loaded_id;
std::string g_good_id;

std::string loaded_id() {
    std::lock_guard<std::mutex> lock(g_model_mutex);
    return g_loaded_id;
}

std::vector<std::string> read_lines(const char * path) {
    std::vector<std::string> out;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (!line.empty() && line[0] != '#') {
            out.push_back(line);
        }
    }
    return out;
}

// The switch as GET models says it, for the event stream's model event
// (patches/sdcpp/0079): called whenever it changes.
void publish_model_state() {
    const auto active = read_lines(kModel);
    sd_server_set_model_state(
        model_state_json(active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching).c_str());
}

// The switch is over: no longer switching, and clients that wait for it learn so.
void end_switch() {
    {
        std::lock_guard<std::mutex> lock(g_switch_mutex);
        g_switching = false;
    }
    g_switch_cv.notify_all();
    publish_model_state();
}

// A system notification on the TV.
void notify(const char * text) {
    struct {
        uint8_t reserved[45];
        char    message[3075];
    } request = {};
    std::snprintf(request.message, sizeof(request.message), "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

// One line to the kernel log, which klogsrv streams to the PC
// (scripts/ps5sd-app.sh log -f).
void klog(const std::string & line) {
    sceKernelDebugOutText(0, (line + "\n").c_str());
}

// What the app is doing: on the screen, the log and the kernel log, and
// without a screen (PS5SD_NO_DISPLAY) in a notification too.
void set_phase(const std::string & phase, const std::string & detail = {}) {
    g_status.set_phase(phase, detail);
    const std::string line = "PS5SD: " + phase + (detail.empty() ? "" : ": " + detail);
    std::printf("ps5sd: status: %s\n", line.c_str());
    klog(line);
#ifdef PS5SD_NO_DISPLAY
    notify(line.c_str());
#endif
}

// A notification for an outcome the screen also shows; the no-display build
// has already sent one for the phase (set_phase).
void notify_outcome(const char * text) {
#ifndef PS5SD_NO_DISPLAY
    notify(text);
#else
    (void) text;
#endif
}

// A quit request from the PC: the app ends itself the way the system expects
// (exit() and _Exit() end in SIGSYS for a title; killing one that is
// rendering has been followed by lost consoles). A running server is stopped
// first and the title ends only once sd_server() has returned, so no
// generation is on the GPU when it goes. The request is latched: the quit file
// stays until the very end (scripts/ps5sd-app.sh close waits for it to go),
// and a withdrawn file does not cancel a stop that has begun.
// The quit file is looked for on a thread of its own, once a second: an
// access() on /data can wait behind other I/O, and the main loop must keep
// presenting frames, or a Close from the home screen finds no GPU suspend
// point and ends in a crash report (docs/CONSOLE.md).
void watch_quit_file() {
    std::thread([] {
        while (!g_quit_file) {
            if (access(kQuit, F_OK) == 0) {
                g_quit_file = true;
            }
            sceKernelUsleep(1000 * 1000);
        }
    }).detach();
}

// On a Close from the home screen the system suspends the title first, and the
// kernel waits for it to pass a GPU suspend point; 25 s after the last one it
// ends the title with 0xa0d0c00f and a coredump (docs/CONSOLE.md, "Close").
// RADV passes one after each submission and ps5-opengl one at each present,
// so a main loop that is stuck while the server is idle passes none. This
// thread passes one every 100 ms, whatever the main loop does.
// PS5SD_SUSPEND_THREAD=0 in env.txt leaves it out, for measuring.
void keep_passing_suspend_points() {
    if (const char * v = std::getenv("PS5SD_SUSPEND_THREAD"); v != nullptr && std::string(v) == "0") {
        std::printf("ps5sd: no suspend point thread (PS5SD_SUSPEND_THREAD=0)\n");
        return;
    }
    std::thread([] {
        bool reported = false;
        for (;;) {
            const int32_t result = sceAgcSuspendPoint();
            if (result != 0 && !reported) {
                reported = true;
                std::printf("ps5sd: sceAgcSuspendPoint failed: 0x%08x\n", (unsigned) result);
            }
            sceKernelUsleep(100 * 1000);
        }
    }).detach();
}

// PS5SD_TEST_STALL=<seconds> in env.txt: the main loop sleeps that long once,
// 20 s after the start, as one that hangs would, to test a Close from the home
// screen meanwhile (keep_passing_suspend_points). With a display it sleeps in
// the middle of a frame, drawn and not yet shown, as in the Close that failed;
// between two frames a Close suspends the title at once.
void test_stall_once() {
    static const int  seconds = [] {
        const char * v = std::getenv("PS5SD_TEST_STALL");
        return v != nullptr ? std::atoi(v) : 0;
    }();
    static const auto start = std::chrono::steady_clock::now();
    static bool       done  = false;
    if (seconds <= 0 || done || std::chrono::steady_clock::now() - start < std::chrono::seconds(20)) {
        return;
    }
    done = true;
    std::printf("ps5sd: test stall: the main loop sleeps %d s\n", seconds);
    klog("PS5SD: test stall: the main loop sleeps " + std::to_string(seconds) + " s");
    sceKernelUsleep(static_cast<uint32_t>(seconds) * 1000u * 1000u);
    std::printf("ps5sd: test stall over\n");
}

void stop_model_move();  // below, with the mover

void quit_if_asked() {
    using clock = std::chrono::steady_clock;
    static clock::time_point asked;
    if (!g_quit_requested) {
        if (!g_quit_file) {
            return;
        }
        g_quit_requested = true;
        asked            = clock::now();
        std::printf("ps5sd: quit requested\n");
        // Downloads stop where they are (the queue keeps what is on disk) and
        // carry on at the next start; the quit does not wait for them.
        downloader_stop();
        gallery_copier().request_stop();
        // A move of the models stops while it copies: nothing is switched, and the next one goes on.
        stop_model_move();
        if (g_server_started && !g_server_done) {
            set_phase("Stopping the server");
            sd_server_terminate();
        }
        g_switch_cv.notify_all();
    }
    if (g_worker_busy) {
        if (clock::now() - asked < std::chrono::seconds(kStopWaitSeconds)) {
            return;  // asked again on the main loop's next pass
        }
        std::printf("ps5sd: the server did not stop in %d s; ending anyway\n", kStopWaitSeconds);
    }
    unlink(kQuit);
    std::fflush(nullptr);
    sceSystemServiceLoadExec("exit", nullptr);
}

// The free parts of the direct memory pool that a buffer of 2 MiB and more can
// use (2 MiB aligned): their sum, the largest and how many. Each GPU buffer is
// one physically contiguous block of the pool (PS5_Mesa's radv_ps5_memory_alloc),
// so the largest part is the largest buffer that can be made now.
// sceKernelAvailableDirectMemorySize gives one free part of a range, so the
// ranges left and right of it are asked again.
struct PoolFree {
    size_t total   = 0;
    size_t largest = 0;
    int    parts   = 0;
};

PoolFree pool_free(int64_t pool) {
    constexpr size_t kAlign = 2 * 1024 * 1024;
    PoolFree         out;
    std::vector<std::pair<int64_t, int64_t>> ranges = { { 0, pool } };
    while (!ranges.empty() && out.parts < 100000) {
        const auto range = ranges.back();
        ranges.pop_back();
        if (range.second - range.first < static_cast<int64_t>(kAlign)) {
            continue;
        }
        int64_t at   = 0;
        size_t  size = 0;
        if (sceKernelAvailableDirectMemorySize(range.first, range.second, kAlign, &at, &size) != 0 || size == 0 ||
            at < range.first || at + static_cast<int64_t>(size) > range.second) {
            continue;
        }
        out.total += size;
        out.largest = std::max(out.largest, size);
        out.parts++;
        ranges.push_back({ range.first, at });
        ranges.push_back({ at + static_cast<int64_t>(size), range.second });
    }
    return out;
}

// Where the memory is: the direct memory pool's free part (models, the GPU
// heap and the platform's malloc all come from it), the CPU heap, and what
// ggml says about each device.
void log_memory(const char * when) {
    int64_t       at   = 0;
    size_t        free = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    sceKernelAvailableDirectMemorySize(0, pool, 2 * 1024 * 1024, &at, &free);
    const PoolFree parts = pool_free(pool);
    struct ps5_heap_stats heap = {};
    ps5_heap_stats(&heap);
    std::printf("ps5sd: memory %s: pool free %.2f of %.2f GiB (in %d parts: %.2f GiB, the largest %.2f), cpu heap %.2f GiB "
                "(peak %.2f)",
                when, free / kGiB, pool / kGiB, parts.parts, parts.total / kGiB, parts.largest / kGiB,
                heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        size_t dev_free = 0, dev_total = 0;
        ggml_backend_dev_memory(ggml_backend_dev_get(i), &dev_free, &dev_total);
        std::printf(", %s free %zu total %zu", ggml_backend_dev_name(ggml_backend_dev_get(i)), dev_free, dev_total);
    }
    std::printf("\n");
    g_status.set_memory(free / kGiB, pool / kGiB);
}

// The last lines of a title that ends on an exception nothing caught: libc++
// prints its type, this adds what it said and where memory stood, which is
// what explained the one in docs/CONSOLE.md ("PS5SD ended by a full CPU heap").
// No locks (the thread that threw may hold g_status's) and as little
// allocation as can be: the cause may be a full heap.
// An allocation that fails inside ggml's own C code asserted and ended the title:
// a guide image with the hires fix at 2048x2048 ran the CPU heap out ("Internal
// Memory is running out"), and ggml_init's GGML_ASSERT(ctx->mem_buffer != NULL)
// aborted (docs/CONSOLE.md). As std::bad_alloc it ends the job instead, which
// the server reports as not enough memory (patches/sdcpp/0071), and the title
// stays. ggml.c is built with -fexceptions (build-app.sh), so the exception
// unwinds through ggml_abort. Any other assertion still aborts.
void on_ggml_abort(const char * message) {
    if (message != nullptr && std::strstr(message, "mem_buffer != NULL") != nullptr) {
        std::printf("ps5sd: ggml ran out of memory (%s); the run fails, PS5SD stays\n", message);
        throw std::bad_alloc();
    }
}

[[noreturn]] void on_terminate() {
    static char what[256];
    std::snprintf(what, sizeof what, "%s", "no exception (std::terminate was called)");
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception & x) {
            std::snprintf(what, sizeof what, "%s", x.what());
        } catch (...) {
            std::snprintf(what, sizeof what, "%s", "an exception that is not a std::exception");
        }
    }
    std::printf("ps5sd: ending on an uncaught exception: %s\n", what);
    int64_t       at   = 0;
    size_t        free = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    sceKernelAvailableDirectMemorySize(0, pool, 2 * 1024 * 1024, &at, &free);
    struct ps5_heap_stats heap = {};
    ps5_heap_stats(&heap);
    std::printf("ps5sd: memory at the end: pool free %.2f of %.2f GiB (the largest part), cpu heap %.2f GiB (peak %.2f)\n",
                free / kGiB, pool / kGiB, heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
    std::fflush(stdout);
    std::abort();
}

// stable-diffusion.cpp's and ggml's log: to app.log, and the readable part to
// the screen.
void on_log(enum sd_log_level_t level, const char * text, void *) {
    static const char * const kLevels[] = { "debug", "verbose", "info", "warn", "error" };
    if (level == SD_LOG_DEBUG) {
        return;
    }
    std::printf("sd %s: %s", kLevels[level], text);
    if (level >= SD_LOG_INFO) {
        g_status.log(text);
    }
}

// Every step of loading (bytes) and sampling (denoiser steps), with its time.
void on_progress(int step, int steps, float seconds, void *) {
    using clock = std::chrono::steady_clock;
    static clock::time_point last;
    const clock::time_point  now = clock::now();
    const double wall = step <= 1 ? 0.0 : std::chrono::duration<double>(now - last).count();
    last = now;
    std::printf("ps5sd: step %d/%d, %.3f s/it (%.3f s since the last)\n", step, steps, seconds, wall);
    g_status.set_progress(step, steps, seconds);
#ifdef PS5SD_NO_DISPLAY
    // Without a screen, a notification at each quarter of the steps.
    static int last_quarter = -1;
    const int  quarter      = steps > 0 ? step * 4 / steps : 0;
    if (step <= 1) {
        last_quarter = 0;
    }
    if (steps > 0 && quarter > last_quarter) {
        last_quarter = quarter;
        char line[128];
        std::snprintf(line, sizeof(line), "PS5SD: step %d/%d, %.2f s/it", step, steps, seconds);
        klog(line);
        notify(line);
    }
#endif
}

// /data/PS5SD/outputs/YYYYMMDD-HHMMSS.png, in the console's local time.
std::string output_path() {
    const std::time_t t = std::time(nullptr);
    std::tm tm = {};
    localtime_r(&t, &tm);
    char name[64];
    std::snprintf(name, sizeof(name), "%s/%04d%02d%02d-%02d%02d%02d.png", kOutputs, tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return name;
}

void log_devices() {
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        size_t free = 0, total = 0;
        ggml_backend_dev_memory(dev, &free, &total);
        std::printf("ps5sd: device %zu %s (%s): %.2f / %.2f GiB free\n", i, ggml_backend_dev_name(dev),
                    ggml_backend_dev_description(dev), free / kGiB, total / kGiB);
    }
}

// PS5SD_READTEST in env.txt: disk read tests before the server loads a model,
// separated by ';', each "path:offset_mb:mb:threads:block_kb:dest". The threads
// read neighbouring parts of the range with pread, block after block, into a
// destination of up to 256 MiB, each into its own slice from the start again
// when the slice is full. dest "heap" is malloc's memory; "vk" is ggml-vulkan's
// pinned host buffer, GPU-visible memory as the weights get. A part of the file
// read before comes from the cache, so each test should name a range no
// earlier one read.
void read_test(const std::string & spec) {
    std::vector<std::string> f;
    for (size_t at = 0;;) {
        const size_t c = spec.find(':', at);
        f.push_back(spec.substr(at, c == std::string::npos ? std::string::npos : c - at));
        if (c == std::string::npos) {
            break;
        }
        at = c + 1;
    }
    if (f.size() < 6) {
        std::printf("ps5sd: read test \"%s\": want path:offset_mb:mb:threads:block_kb:heap|vk\n", spec.c_str());
        return;
    }
    const uint64_t    offset  = std::strtoull(f[1].c_str(), nullptr, 10) * 1000000;
    const uint64_t    total   = std::max<uint64_t>(1, std::strtoull(f[2].c_str(), nullptr, 10)) * 1000000;
    const int         threads = std::max(1, std::atoi(f[3].c_str()));
    const size_t      block   = static_cast<size_t>(std::max(4, std::atoi(f[4].c_str()))) * 1024;
    const std::string dest    = f[5];
    const int         fd      = ::open(f[0].c_str(), O_RDONLY);
    if (fd < 0) {
        std::printf("ps5sd: read test %s: %s\n", f[0].c_str(), std::strerror(errno));
        return;
    }
    const size_t slice = std::max(block, std::min<size_t>(256u << 20, static_cast<size_t>(total)) / threads / block * block);
    std::vector<char>     heap;
    ggml_backend_buffer_t buffer = nullptr;
    char *                base   = nullptr;
    if (dest == "vk") {
        buffer = ggml_backend_buft_alloc_buffer(ggml_backend_vk_host_buffer_type(), slice * threads);
        base   = buffer != nullptr ? static_cast<char *>(ggml_backend_buffer_get_base(buffer)) : nullptr;
    } else {
        heap.resize(slice * threads);
        base = heap.data();
    }
    if (base == nullptr) {
        std::printf("ps5sd: read test: no %s buffer of %zu MiB\n", dest.c_str(), (slice * threads) >> 20);
        ::close(fd);
        return;
    }
    const uint64_t           part = total / threads;
    std::atomic<uint64_t>    got{ 0 };
    std::atomic<bool>        failed{ false };
    std::vector<std::thread> pool;
    const auto               t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < threads; i++) {
        pool.emplace_back([&, i] {
            uint64_t   at  = offset + part * i;
            const auto end = at + part;
            size_t     pos = 0;
            while (at < end && !failed) {
                const size_t n = static_cast<size_t>(std::min<uint64_t>(block, end - at));
                if (pos + n > slice) {
                    pos = 0;
                }
                const ssize_t r = ::pread(fd, base + slice * i + pos, n, static_cast<off_t>(at));
                if (r <= 0) {
                    failed = true;
                    break;
                }
                at += static_cast<uint64_t>(r);
                pos += static_cast<size_t>(r);
                got += static_cast<uint64_t>(r);
            }
        });
    }
    for (auto & t : pool) {
        t.join();
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("ps5sd: read test %s at %.0f MB: %.0f MB, %d thread(s), %zu KiB blocks into %s: %.2f s, %.0f MB/s%s\n",
                f[0].c_str(), offset / 1e6, got / 1e6, threads, block / 1024, dest.c_str(), s,
                s > 0 ? got / 1e6 / s : 0.0, failed ? " (a read failed)" : "");
    ::close(fd);
    if (buffer != nullptr) {
        ggml_backend_buffer_free(buffer);
    }
}

void read_tests(const std::string & specs) {
    for (size_t at = 0; at <= specs.size();) {
        size_t end = specs.find(';', at);
        if (end == std::string::npos) {
            end = specs.size();
        }
        if (end > at) {
            read_test(specs.substr(at, end - at));
        }
        at = end + 1;
    }
}

// The one-shot generation (PS5SD_ONESHOT=1), on the worker thread: open the
// GPU, load the model, make one image, save it, free the model.
void generate_once() {
    log_devices();
    log_memory("before loading");

    GenOptions options;
    if (const auto model = read_lines(kModel); !model.empty()) {
        // A library id is the checkpoint it names; a path stays a path.
        options.model = model[0];
        ModelEntry  entry;
        std::string ignored;
        if (library().find(model[0], entry, ignored)) {
            for (size_t i = 0; i + 1 < entry.args.size(); i++) {
                if (entry.args[i] == "-m" || entry.args[i] == "--model") {
                    options.model = entry.args[i + 1];
                }
            }
        }
    }
    std::string error;
    if (!parse_gen_args(read_lines(kArgs), options, error)) {
        std::printf("ps5sd: %s\n", error.c_str());
        set_phase("Nothing to do", error);
        notify_outcome(("PS5SD: " + error).c_str());
        return;
    }
    sd_ctx_params_t     ctx_params;
    sd_img_gen_params_t gen_params;
    options.to_params(ctx_params, gen_params);
    if (char * text = sd_ctx_params_to_str(&ctx_params)) {
        std::printf("ps5sd: context\n%s", text);
        std::free(text);
    }

    const std::string model = options.model.empty() ? options.diffusion_model : options.model;
    set_phase("Loading the model", model);
    const auto t0 = std::chrono::steady_clock::now();
    sd_ctx_t * ctx = new_sd_ctx(&ctx_params);
    const auto t1 = std::chrono::steady_clock::now();
    if (ctx == nullptr) {
        std::printf("ps5sd: the model did not load\n");
        set_phase("The model did not load", "See /data/PS5SD/app.log");
        notify_outcome("PS5SD: the model did not load, see /data/PS5SD/app.log");
        log_memory("after a failed load");
        return;
    }
    std::printf("ps5sd: context ready in %.1f s\n", std::chrono::duration<double>(t1 - t0).count());
    log_memory("after loading");

    if (char * text = sd_img_gen_params_to_str(&gen_params)) {
        std::printf("ps5sd: generation\n%s", text);
        std::free(text);
    }
    set_phase("Generating", options.prompt);
    // The result owns its images and their generation info (the sd.cpp of PS5SD 1.1.0 on).
    sd_image_generation_result_t * result = nullptr;
    const bool   ok     = generate_image(ctx, &gen_params, &result);
    const int    count  = ok && result != nullptr ? result->count : 0;
    const auto   t2     = std::chrono::steady_clock::now();
    std::printf("ps5sd: generate_image %s, %d image(s) in %.1f s\n", ok ? "done" : "failed", count,
                std::chrono::duration<double>(t2 - t1).count());
    log_memory("after generating");

    if (count > 0 && result->items[0].image.data != nullptr) {
        mkdir(kOutputs, 0777);
        const std::string path = output_path();
        char parameters[1024];
        std::snprintf(parameters, sizeof(parameters),
                      "%s\nSteps: %d, CFG scale: %.1f, Seed: %lld, Size: %dx%d, Sampler: %s, Model: %s, PS5SD %s",
                      options.prompt.c_str(), options.steps, options.cfg_scale, (long long) options.seed,
                      options.width, options.height, sd_sample_method_name(options.sample_method), model.c_str(),
                      PS5SD_VERSION);
        const sd_image_t & im = result->items[0].image;
        const bool saved = stbi_write_png(path.c_str(), (int) im.width, (int) im.height, (int) im.channel, im.data, 0,
                                          parameters) != 0;
        std::printf("ps5sd: %s %s\n", saved ? "saved" : "could not save", path.c_str());
        if (saved) {
            g_status.set_result(path);
        }
        set_phase(saved ? "Done" : "The image could not be saved", path);
        notify_outcome(saved ? "PS5SD: image saved to /data/PS5SD/outputs" : "PS5SD: the image could not be saved");
    } else {
        set_phase("Generation failed", "See /data/PS5SD/app.log");
        notify_outcome("PS5SD: generation failed, see /data/PS5SD/app.log");
    }
    free_sd_image_generation_result(result);
    free_sd_ctx(ctx);
    log_memory("after freeing the model");
}

// One start of sd-server: its command line, and the model it loads.
struct ServerPlan {
    std::vector<std::string> args;
    std::string              id;    // the library's id ("" for server-args.txt's own -m)
    std::string              name;  // for the screen
};

// sd-server's command line: the active model's arguments (model.txt's entry
// in the library), the app's defaults, then server-args.txt (one argument a
// line). With an entry, server-args.txt's own model options are left out;
// without model.txt, server-args.txt must name the model. The entry's own
// settings ("# defaults:") are not on the command line: apply_preset_settings
// sets them at run time. sd-server appends to a string option given twice
// (--backend Vulkan --backend CPU would be "Vulkan,CPU"), so a default is only
// added when no argument names that option itself.
bool server_plan(ServerPlan & plan, std::string & error) {
    std::vector<std::string> extra  = read_lines(kServerArgs);
    const auto               active = read_lines(kModel);
    std::vector<std::string> model_args;
    if (!active.empty()) {
        ModelEntry entry;
        if (!library().find(active[0], entry, error)) {
            error = "model.txt: " + error;
            return false;
        }
        std::vector<std::string> kept;
        for (size_t i = 0; i < extra.size(); i++) {
            if (is_model_path_option(extra[i]) && i + 1 < extra.size()) {
                std::printf("ps5sd: server-args.txt: %s %s left out, the model is %s\n", extra[i].c_str(),
                            extra[i + 1].c_str(), entry.id.c_str());
                i++;
                continue;
            }
            kept.push_back(extra[i]);
        }
        extra      = kept;
        model_args = entry.args;
        plan.id    = entry.id;
        plan.name  = entry.name;
    }
    std::vector<std::string> given = model_args;
    given.insert(given.end(), extra.begin(), extra.end());
    const auto names = [&](std::initializer_list<const char *> options) {
        for (const auto & a : given) {
            for (const char * o : options) {
                if (a == o) {
                    return true;
                }
            }
        }
        return false;
    };
    if (!names({ "-m", "--model", "--diffusion-model" })) {
        error = "no model: put a model's id or path in /data/PS5SD/model.txt";
        return false;
    }
    if (plan.name.empty()) {
        plan.name = read_server_config(kModel, kServerArgs, kPort).model;
    }
    std::vector<std::string> & args = plan.args;
    args = { "sd-server" };
    args.insert(args.end(), model_args.begin(), model_args.end());
    // Every interface, so the PC and the PS5's browser reach it.
    if (!names({ "-l", "--listen-ip" })) {
        args.insert(args.end(), { "--listen-ip", "0.0.0.0" });
    }
    if (!names({ "--listen-port" })) {
        args.insert(args.end(), { "--listen-port", std::to_string(kPort) });
    }
    // Every image also as a PNG in outputs, listed at /ps5sd/v1/gallery.
    if (!names({ "--output-dir" })) {
        args.insert(args.end(), { "--output-dir", kOutputs });
    }
    // As in the one-shot (gen_args.cpp): the console's GPU, and no auto-fit,
    // which would count the one pool of direct memory twice (as RAM and VRAM).
    if (!names({ "--backend" })) {
        args.insert(args.end(), { "--backend", "Vulkan" });
    }
    if (!names({ "--auto-fit" })) {
        args.insert(args.end(), { "--auto-fit", "off" });
    }
    // Directories sd-server looks in (`<lora:name:1>` in a prompt, textual
    // inversions); they need not exist. Never left empty: the server checks
    // the embeddings directory with the throwing std::filesystem::exists, and
    // on the console stat("") fails with EINVAL, not ENOENT, which libc++
    // throws on.
    if (!names({ "--lora-model-dir" })) {
        args.insert(args.end(), { "--lora-model-dir", loras_dir() });
    }
    // The text encoder's result for the last prompt only (sd.cpp keeps 4): the
    // same prompt with a new seed still skips the encoder. Each entry is CPU heap,
    // which comes from the same pool as the model: about 30 MB for FLUX.2 Klein 9B
    // (Qwen3-8B), and 4 of them rose the heap by 0.1 GiB on the console.
    if (!names({ "--conditioning-cache-size" })) {
        args.insert(args.end(), { "--conditioning-cache-size", "1" });
    }
    if (!names({ "--embd-dir" })) {
        args.insert(args.end(), { "--embd-dir", kEmbeddings });
    }
    // Upscaler models for the hires fix and POST /sdcpp/v1/upscale (sd-server
    // lists the top of the folder).
    if (!names({ "--hires-upscalers-dir" })) {
        args.insert(args.end(), { "--hires-upscalers-dir", kUpscalers });
    }
    args.insert(args.end(), extra.begin(), extra.end());
    for (size_t i = 0; i + 1 < args.size(); i++) {
        if (args[i] == "--listen-port") {
            g_server_port = std::atoi(args[i + 1].c_str());
        }
    }
    return true;
}

// sd-server without a model: the web UI, the gallery and the app's routes,
// so a fresh install can download and pick its first model. The listen
// address and port as server-args.txt gives them, if it does; the server
// options of a start when there is no model (run_server adds --standby).
ServerPlan standby_plan() {
    ServerPlan plan;
    plan.name                     = "no model";
    std::string                    ip   = "0.0.0.0";
    std::string                    port = std::to_string(kPort);
    const std::vector<std::string> extra = read_lines(kServerArgs);
    for (size_t i = 0; i + 1 < extra.size(); i++) {
        if (extra[i] == "-l" || extra[i] == "--listen-ip") {
            ip = extra[i + 1];
        } else if (extra[i] == "--listen-port") {
            port = extra[i + 1];
        }
    }
    g_server_port = std::atoi(port.c_str());
    plan.args = { "sd-server", "--listen-ip", ip, "--listen-port", port, "--output-dir", kOutputs };
    return plan;
}

// model.txt, written whole or not at all.
bool write_active_model(const std::string & id) {
    const std::string tmp = std::string(kModel) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << id << "\n";
        if (!out) {
            return false;
        }
    }
    return std::rename(tmp.c_str(), kModel) == 0;
}

// The entry's settings ("# defaults:") as the server's request defaults, set
// at run time, so a switch needs no restart; nullptr clears them (standby).
void apply_preset_settings(const ModelEntry * entry) {
    if (entry == nullptr) {
        sd_server_set_request_defaults(-1, -1, "", "", -1, -1);
        sd_server_set_preset_extras(-1, "", "", "");
        return;
    }
    const PresetSettings settings = preset_settings(entry->defaults);
    sd_server_set_request_defaults(settings.steps, settings.cfg, settings.sampler.c_str(), settings.scheduler.c_str(),
                                   settings.width, settings.height);
    // a checkpoint's name is its file, which the PNG has as "Model:" already
    sd_server_set_preset_extras(settings.clip_skip, entry->prompt_starter.c_str(), entry->negative_starter.c_str(),
                                entry->kind == "preset" ? entry->name.c_str() : "");
}

void start_thread(std::function<void()> & fn);  // below

// Loads plan into the running server (standby: unloads the model). Sets the
// screen's model and phase, and the preset's settings as the request defaults.
// True when it loaded.
bool load_plan(const ServerPlan & plan, bool standby) {
    g_standby = standby;
    // one printf: the server's threads log at the same time
    std::string line = standby ? "ps5sd: load --standby" : "ps5sd: load";
    for (size_t i = 1; !standby && i < plan.args.size(); i++) {
        line += " " + plan.args[i];
    }
    std::printf("%s\n", line.c_str());
    g_status.set_model(plan.name);
    g_status.set_port(g_server_port.load());
    if (standby) {
        set_phase("Starting without a model", "the web UI on port " + std::to_string(g_server_port.load()));
    } else {
        set_phase("Loading the model", plan.name + ", then the API on port " + std::to_string(g_server_port.load()));
    }
    {
        std::lock_guard<std::mutex> lock(g_model_mutex);
        g_loaded_id.clear();
    }
    publish_model_state();
    // The settings of the entry being loaded (none in standby, or when
    // server-args.txt names the model itself).
    ModelEntry  entry;
    std::string ignored;
    if (!standby && !plan.id.empty() && library().find(plan.id, entry, ignored)) {
        apply_preset_settings(&entry);
    } else {
        apply_preset_settings(nullptr);
    }
    std::vector<std::string> args = standby ? std::vector<std::string>{ "sd-server", "--standby" } : plan.args;
    std::vector<char *>      argv;
    for (auto & a : args) {
        argv.push_back(a.data());
    }
    argv.push_back(nullptr);
    sd_server_failure_log_begin();
    const int rc = sd_server_load((int) args.size(), argv.data());
    std::printf("ps5sd: sd_server_load returned %d\n", rc);
    return rc == 0;
}

// The server on a thread of its own, started once (patches/sdcpp/0078): it
// serves until a quit request, and a model switch loads the next model into it
// without stopping it, so the API, the web UI and their event streams stay up.
// This worker loads the model model.txt names, and again after each switch; when
// one does not load it goes back to the last one that worked, or to none
// (standby), so the web UI stays.
void run_server() {
    struct NotBusy {
        ~NotBusy() { g_worker_busy = false; }
    } not_busy;
    log_devices();
    if (const char * v = std::getenv("PS5SD_READTEST"); v != nullptr && *v != '\0') {
        read_tests(v);
    }
    log_memory("before loading");

    // The server's address, port and options: those of the model's arguments,
    // which sd-server reads and leaves to sd_server_load().
    static std::vector<std::string> server_args;
    {
        std::string error;
        ServerPlan  plan;
        server_args = server_plan(plan, error) ? plan.args : standby_plan().args;
        server_args.insert(server_args.begin() + 1, "--standby");
    }
    static std::function<void()> serve = [] {
        std::vector<char *> argv;
        for (auto & a : server_args) {
            argv.push_back(a.data());
        }
        argv.push_back(nullptr);
        const int rc = sd_server((int) server_args.size(), argv.data());
        std::printf("ps5sd: sd_server returned %d\n", rc);
        log_memory("after the server");
        {
            // done however it ended, so a quit request does not wait out its time
            std::lock_guard<std::mutex> lock(g_switch_mutex);
            g_server_done = true;
        }
        g_switch_cv.notify_all();
    };
    if (g_quit_requested) {
        return;
    }
    g_server_done    = false;
    g_server_started = true;
    start_thread(serve);

    bool force_standby = false;  // a model failed to load with none to go back to
    while (!g_quit_requested && !g_server_done) {
        std::string error;
        ServerPlan  plan;
        const bool  moving  = g_hold_standby;
        const bool  standby = force_standby || moving || !server_plan(plan, error);
        if (standby) {
            // No model yet (a fresh install), or model.txt names one that is
            // gone or does not load: the web UI without one, to fetch or pick one.
            // While the models move to another drive, none is loaded either.
            std::printf("ps5sd: %s; standby without a model\n",
                        moving ? "the models are moving" : force_standby ? "the model did not load" : error.c_str());
            plan = standby_plan();
        }
        force_standby = false;
        const bool        ok   = load_plan(plan, standby);
        const std::string port = std::to_string(g_server_port.load());
        if (g_quit_requested || g_server_done) {
            break;
        }
        if (ok && standby && moving) {
            set_phase("Moving the models", "No images until they are moved");
        } else if (ok && standby) {
            set_phase("No model loaded", "Web UI on port " + port + ": download or pick one under Models");
            notify_outcome(("PS5SD: no model loaded; web UI on port " + port + ", tab Models").c_str());
        } else if (ok) {
            {
                std::lock_guard<std::mutex> lock(g_model_mutex);
                g_loaded_id = plan.id;
                g_good_id   = plan.id;
            }
            ++g_model_loads;
            g_largest_ok = 0;
            log_memory("after loading");
            set_phase("Ready", "API and web UI on port " + port);
            notify_outcome(("PS5SD: ready, API and web UI on port " + port).c_str());
        } else {
            if (!plan.id.empty()) {
                // Why, for the web UI (GET models' load_error) and the log: what
                // sd.cpp said, or what the file is when it is only a part of a model.
                ModelEntry  entry;
                std::string ignored;
                std::string why = sd_server_failure_reason("");
                const std::string prefix = "Generation failed: ";
                if (why.compare(0, prefix.size(), prefix) == 0) {
                    why.erase(0, prefix.size());
                }
                why = load_reason(why);
                if (why.empty() && library().find(plan.id, entry, ignored)) {
                    why = part_reason(entry);
                    if (why.empty()) {
                        // a format that runs otherwise (FP8, turned into BF16 as it runs) may be why
                        const EntryFormat f = entry_format(entry);
                        if (!f.format.label.empty()) {
                            why = "sd.cpp stopped while loading it. " + f.file + " is " + f.format.label + ": " +
                                  f.format.note;
                        }
                    }
                }
                if (why.empty()) {
                    why = "sd.cpp stopped while loading it and did not say why; /data/PS5SD/app.log has its last lines. "
                          "A damaged or incomplete file, or a model PS5SD's stable-diffusion.cpp does not know, ends so.";
                }
                std::printf("ps5sd: %s did not load: %s\n", plan.id.c_str(), why.c_str());
                set_load_error(plan.id, plan.name + " did not load: " + why);
            }
            log_memory("after the failed load");
            std::string good;
            {
                std::lock_guard<std::mutex> lock(g_model_mutex);
                good = g_good_id;
            }
            if (!good.empty() && good != plan.id && write_active_model(good)) {
                // A switch to a model that does not load (not enough memory, a
                // broken file): back to the one that worked, so the web UI stays.
                std::printf("ps5sd: %s did not load, back to %s\n", plan.id.c_str(), good.c_str());
                notify_outcome(("PS5SD: " + plan.name + " did not load, back to the last model").c_str());
                continue;
            }
            // Nothing that worked to go back to: the web UI stays up anyway.
            std::printf("ps5sd: %s did not load\n", plan.id.c_str());
            notify_outcome(("PS5SD: " + plan.name + " did not load, see /data/PS5SD/app.log").c_str());
            force_standby = true;
            continue;
        }
        end_switch();
        // the next switch, a quit, or the server's end
        std::unique_lock<std::mutex> lock(g_switch_mutex);
        g_switch_cv.wait(lock, [] { return g_switch_pending || g_quit_requested || g_server_done; });
        g_switch_pending = false;
        if (!g_quit_requested && !g_server_done) {
            std::printf("ps5sd: switching the model\n");
        }
    }
    end_switch();
    {
        // a quit stops the server (quit_if_asked); the worker is busy until it has
        std::unique_lock<std::mutex> lock(g_switch_mutex);
        g_switch_cv.wait(lock, [] { return g_server_done.load(); });
    }
    if (g_quit_requested) {
        set_phase("Server stopped");
        return;
    }
    // The port could not be bound, or an argument was wrong (the usage is in the log).
    set_phase("The server stopped", "See /data/PS5SD/app.log");
    notify_outcome("PS5SD: the server stopped, see /data/PS5SD/app.log");
}

// The console's address on the local network, for the dashboard's
// "http://<address>:<port>" and its QR code. Connecting a UDP socket sends
// nothing; the kernel only picks the interface a packet to that address would
// leave by, and getsockname() names it. Needs a default route; without one,
// PS5SD_ADDRESS in env.txt sets the address by hand. The approach comes from
// Machete PS5SD (github.com/VenezuelanBiggie24/Machete-PS5SD-IMG-and-VID).
std::string lan_address() {
    if (const char * v = std::getenv("PS5SD_ADDRESS"); v != nullptr && *v != '\0') {
        return v;
    }
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return {};
    }
    sockaddr_in to     = {};
    to.sin_family      = AF_INET;
    to.sin_port        = htons(53);
    to.sin_addr.s_addr = htonl(0x08080808);  // 8.8.8.8; any address off the local network does
    sockaddr_in local  = {};
    socklen_t   len    = sizeof(local);
    std::string out;
    if (connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr *>(&local), &len) == 0) {
        const uint32_t a = ntohl(local.sin_addr.s_addr);
        if (a != 0 && (a >> 24) != 127) {
            char text[16];
            std::snprintf(text, sizeof(text), "%u.%u.%u.%u", a >> 24, (a >> 16) & 255u, (a >> 8) & 255u, a & 255u);
            out = text;
        }
    }
    close(s);
    return out;
}

// From the main loop: looks every 5 s while the address is not known, then
// once a minute (a new DHCP lease).
void watch_address() {
    static std::chrono::steady_clock::time_point next;
    static std::string                           known;
    const auto now = std::chrono::steady_clock::now();
    if (now < next) {
        return;
    }
    const std::string address = lan_address();
    next = now + (address.empty() ? std::chrono::seconds(5) : std::chrono::seconds(60));
    if (address != known) {
        known = address;
        g_status.set_address(address);
        std::printf("ps5sd: address %s\n", address.empty() ? "not known" : address.c_str());
    }
}

// A thread with a 16 MiB stack, as PS5LM gives llama-server: the console's
// default is small, and a deep frame overflowed one before (PS5SX2 30814bd).
void start_thread(std::function<void()> & fn) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t t{};
    pthread_create(&t, &attr, [](void * p) -> void * {
        try {
            (*static_cast<std::function<void()> *>(p))();
        } catch (const std::exception & e) {
            std::printf("ps5sd: exception: %s\n", e.what());
            set_phase("Stopped by an error", e.what());
        } catch (...) {
            std::printf("ps5sd: unknown exception\n");
            set_phase("Stopped by an error", "unknown exception");
        }
        std::fflush(nullptr);
        return nullptr;
    }, &fn);
    pthread_attr_destroy(&attr);
}

// ---- The move of the models and LoRAs to another drive (model_move.hpp) -------------------

// Whether a model was loaded when the move began: only then is it loaded again afterwards.
std::atomic<bool> g_move_reload{ false };

// Asks the worker for a load: of model.txt's model, or of none while g_hold_standby is set.
void ask_reload() {
    {
        std::lock_guard<std::mutex> lock(g_switch_mutex);
        g_switching      = true;
        g_switch_pending = true;
    }
    g_switch_cv.notify_all();
    publish_model_state();
}

// Unloads the model for the move and waits until the server has none. A job that runs ends first
// (a load waits for it); the move starts only when none is queued (sd_server_jobs_pending).
bool move_enter_standby(std::string & error) {
    g_move_reload  = !loaded_id().empty();
    g_hold_standby = true;
    if (g_standby && !g_switching && !g_switch_pending) {
        return true;
    }
    ask_reload();
    bool ended;
    {
        std::unique_lock<std::mutex> lock(g_switch_mutex);
        ended = g_switch_cv.wait_for(lock, std::chrono::seconds(kSwitchWaitSeconds), [] {
            return (!g_switching && !g_switch_pending) || g_quit_requested || g_server_done;
        });
    }
    if (g_quit_requested || g_server_done) {
        error = "the app is stopping";
        return false;
    }
    if (!ended || !g_standby) {
        error = "the model was not unloaded after " + std::to_string(kSwitchWaitSeconds / 60) + " minutes";
        return false;
    }
    return true;
}

// After the move, done or not: the model that was loaded comes back, from where the files are now.
void move_leave_standby() {
    g_hold_standby = false;
    if (g_quit_requested || g_server_done) {
        publish_model_state();
    } else if (g_move_reload) {
        ask_reload();
    } else {
        set_phase("No model loaded", "Web UI on port " + std::to_string(g_server_port.load()) +
                                         ": download or pick one under Models");
        publish_model_state();
    }
}

// The title's own writes drop to about 2 MB/s after 1.5 GB, on extended storage as on /data; ftpsrv
// wrote 6 GB to the M.2 at 307 MB/s (docs/CONSOLE.md). PS5SD_MOVE_FTP=0 in env.txt: the title's own, to measure.
std::unique_ptr<MoveSink> make_move_sink(std::string & error) {
    if (const char * v = std::getenv("PS5SD_MOVE_FTP"); v != nullptr && std::atoi(v) == 0) {
        return std::make_unique<LocalMoveSink>();
    }
    auto ftp = std::make_unique<FtpMoveSink>();
    if (!ftp->open(error)) {
        error = "no FTP server answers on the console (" + error + ")";
        return nullptr;
    }
    return ftp;
}

// All files are on the new drive (the mover made its folders): storage.txt names it for the kinds
// that moved (an empty what: both), and the routes, the library and the downloader use its folders
// from now on.
bool move_commit(const std::string & to, const std::vector<std::string> & what, std::string & error) {
    StorageDrives on = storage_drives_now();
    for (const char * kind : { "models", "loras" }) {
        if (what.empty() || std::find(what.begin(), what.end(), kind) != what.end()) {
            (std::string(kind) == "models" ? on.models : on.loras) = to;
        }
    }
    if (!write_storage_drives(kStorage, on)) {
        error = "could not write " + std::string(kStorage);
        return false;
    }
    set_storage_root(on);
    std::printf("ps5sd: %s are on %s now (%s); models on %s, LoRAs on %s\n", move_what_text(what).c_str(), to.c_str(),
                drive_root(to).c_str(), on.models.c_str(), on.loras.c_str());
    return true;
}

// The TV's phase and the log, at each step of a move, a copy (a backup) or a load back.
void on_move_state(const MoveState & st) {
    const std::string what = move_what_text(st.what);  // "the models", "the LoRAs and presets", ...
    const bool        copy = st.mode == "copy", restore = st.mode == "restore";
    const std::string job  = copy ? "copy" : restore ? "load" : "move";
    const std::string title = (copy ? "Copying " : restore ? "Loading " : "Moving ") + what;
    const std::string drive = restore ? "from " + st.from : "to " + st.to;
    if (st.state == "preparing") {
        set_phase(title, copy || restore ? "Checking the space" : "Unloading the model, checking the space on " + st.to);
    } else if (st.state == "copying") {
        set_phase(title, gigabytes_text(st.bytes_done) + " of " + gigabytes_text(st.bytes_total) + " " + drive);
    } else if (st.state == "deleting") {
        set_phase(title, "Deleting the old copies");
    } else if (st.state == "done" || st.state == "failed" || st.state == "cancelled") {
        std::printf("ps5sd: %s of %s from %s to %s %s after %.0f s: %llu of %llu files (%llu there already), %s copied%s%s\n",
                    job.c_str(), what.c_str(), st.from.c_str(), st.to.c_str(), st.state.c_str(), st.seconds,
                    (unsigned long long) st.files_done, (unsigned long long) st.files_total,
                    (unsigned long long) st.skipped, gigabytes_text(st.bytes_done).c_str(), st.error.empty() ? "" : "; ",
                    (st.error + st.warning).c_str());
        const std::string done = copy      ? "PS5SD: " + what + " are copied to " + st.to
                                 : restore ? "PS5SD: " + what + " from " + st.from + " are loaded"
                                           : "PS5SD: " + what + " are on " + st.to + " now";
        notify_outcome((st.state == "done"        ? done
                        : st.state == "cancelled" ? "PS5SD: the " + job + " of " + what + " was cancelled"
                                                  : "PS5SD: the " + job + " of " + what + " failed, see the web UI")
                           .c_str());
    }
}

// The one mover, made on first use and never destroyed (as the gallery copier).
ModelMover & mover() {
    static ModelMover * m = [] {
        MoveHooks h;
        h.enter_standby = move_enter_standby;
        h.leave_standby = move_leave_standby;
        h.commit        = move_commit;
        h.free_space    = [](const std::string & path, uint64_t & free_bytes, std::string & error) {
            return ftp_free_space(path, free_bytes, error);
        };
        h.make_sink = make_move_sink;
        h.on_state  = on_move_state;
        return new ModelMover(h);
    }();
    return *m;
}

// A move starts, or a request that writes into the models' or LoRAs' folders begins: one at a time, so
// a move never starts under such a write, and no such write begins under a move.
std::mutex g_move_gate;
int        g_folder_writes = 0;  // the requests of that kind running now; guarded by g_move_gate

void stop_model_move() {
    mover().cancel();  // ignored when none runs, and once the old copies are being deleted
}

// POST storage/move {"to": "<drive>", "what": ["models", "loras"]}, storage/copy {"to": "<drive>",
// "what": ["models", "loras", "presets"]} (a backup) and storage/restore {"from": "<drive>", "what": [...]}
// (a copy loaded back): the HTTP status, the state (or the error) in out. mode: "move", "copy",
// "restore". Without what: a move takes both kinds, a copy all three, a load back each kind the drive
// has a copy of. One job runs at a time, and none while files are written into the folders.
int start_storage_job(const std::string & mode, const std::string & body, std::string & out) {
    const bool             move = mode == "move", restore = mode == "restore";
    const char *           key  = restore ? "from" : "to";
    const nlohmann::json   j    = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) {
        out = error_json(std::string("the body must be {\"") + key + "\": \"<drive>\"}: console, ext0, ext1 or usb0 to usb7",
                         "invalid_request");
        return 400;
    }
    std::vector<std::string> asked;
    if (j.contains("what") && !j["what"].is_null()) {
        const nlohmann::json & w  = j["what"];
        bool                   ok = w.is_array() && !w.empty();
        for (size_t i = 0; ok && i < w.size(); i++) {
            ok = w[i].is_string();
            if (ok) {
                asked.push_back(w[i].get<std::string>());
            }
        }
        if (!ok) {
            out = error_json(move ? "what must be a list of \"models\" and \"loras\", with at least one of them"
                                  : "what must be a list of \"models\", \"loras\" and \"presets\", with at least one of them",
                             "invalid_request");
            return 400;
        }
    }
    const std::string drive_id = j[key].get<std::string>();
    if (storage_drive_ok(drive_id) && !drive_there("/mnt", drive_id)) {
        // first: an empty mount point holds no copy, which would be the wrong answer
        out = error_json("nothing is mounted at /mnt/" + drive_id, "invalid_request");
        return 400;
    }
    const StorageDrives now = storage_drives_now();
    MovePlan            plan;
    std::string         plan_error;
    const bool          planned = move      ? plan_move(drive_id, asked, now, plan, plan_error)
                                  : restore ? plan_restore(drive_id, asked, now, plan, plan_error)
                                            : plan_copy(drive_id, asked, now, plan, plan_error);
    if (!planned) {
        out = error_json(plan_error, "invalid_request");
        return 400;
    }
    const std::string & from = plan.from;
    const std::string & to   = plan.roots.to_ids.empty() ? drive_id : plan.roots.to_ids[0];
    const std::string   what = move_what_text(plan.what);
    // a move: from may be gone (unplugged): nothing is copied then, and the folders of to are used from now on.
    // A copy needs each source, a load back each place it writes to.
    if (!move) {
        for (size_t i = 0; i < plan.what.size(); i++) {
            const std::string & kind  = plan.what[i];
            const std::string   other = restore ? plan.roots.to_ids[i] : mm_kind_drive(now, kind);
            if (!drive_there("/mnt", other)) {
                out = error_json("the drive " + other + " that holds " + move_what_text({ kind }) +
                                     " is not there; plug it in first",
                                 "conflict");
                return 409;
            }
        }
    }
    const std::string job = move ? "move " : restore ? "load " : "copy ";
    if (g_quit_requested) {
        out = error_json("the app is stopping", "stopping");
        return 409;
    }
    if (mover().running()) {
        const MoveState st = mover().state();
        out = error_json(move_what_text(st.what) + (st.mode == "copy" ? " are being copied" : st.mode == "restore"
                                                                                                 ? " are being loaded"
                                                                                                 : " are being moved") +
                             "; try again when that is done",
                         "conflict");
        return 409;
    }
    if (move && (g_switching || g_switch_pending)) {
        out = error_json("the server is switching the model; move " + what + " when it is done", "switching");
        return 409;
    }
    if (move) {
        if (const int jobs = sd_server_jobs_pending(); jobs > 0) {
            out = error_json(std::to_string(jobs) + (jobs == 1 ? " image job is" : " image jobs are") +
                                 " queued or running; move " + what + " when they are done, or cancel them",
                             "conflict");
            return 409;
        }
    }
    if (downloader_busy()) {
        out = error_json("a download is queued or running; " + job + what + " when it is done, or cancel it", "conflict");
        return 409;
    }
    std::string error;
    {
        // an upload or a lookup that writes into the folders now would leave its file behind in the old ones,
        // or half a file in the copy
        std::lock_guard<std::mutex> lock(g_move_gate);
        if (g_folder_writes > 0) {
            out = error_json("a file is being uploaded, or a model or LoRA looked up; " + job + what + " when it is done",
                             "conflict");
            return 409;
        }
        if (!mover().start(from, to, plan.roots, error)) {
            out = error_json(error, "conflict");
            return 409;
        }
    }
    std::printf("ps5sd: %sof %s from %s to %s asked for\n", job.c_str(), what.c_str(), from.c_str(), to.c_str());
    out = move_state_json(mover().state());
    return 202;
}

// Why a request may not run now because of where the models or the LoRAs are, "" when it may. models
// and loras say which folders it writes into; a download may go to either. While a move runs (of
// either kind: the server has no model then), nothing writes into the folders or loads a model
// (ask_switch says so itself); while a copy or a load back runs, nothing writes into them either (a
// copy would take half a file, a load back could meet one), but a model loads; while the drive that holds a kind is not there, nothing is written
// to its empty mount point. A download is refused only when both drives are gone: with one there, it
// is queued, and the downloader lets it wait if it is for the other (kind_there). Called with
// g_move_gate held.
std::string storage_refusal_locked(bool models, bool loras, bool download) {
    if (!models && !loras && !download) {
        return "";
    }
    if (mover().running()) {
        const MoveState st = mover().state();
        return st.mode == "copy"      ? move_what_text(st.what) + " are being copied to " + st.to + "; try again when the copy is done"
               : st.mode == "restore" ? move_what_text(st.what) + " are being loaded from " + st.from +
                                            "; try again when that is done"
                                      : move_what_text(st.what) + " are being moved to " + st.to + "; try again when the move is done";
    }
    const StorageDrives on = storage_drives_now();
    const bool models_out  = !drive_there("/mnt", on.models), loras_out = !drive_there("/mnt", on.loras);
    const bool models_gone = models_out && (models || (download && loras_out));
    const bool loras_gone  = loras_out && (loras || (download && models_out));
    if (models_gone || loras_gone) {
        const std::string & drive = models_gone ? on.models : on.loras;
        const std::string   what  = on.models == on.loras ? "the models and LoRAs" : models_gone ? "the models" : "the LoRAs";
        return "the drive " + drive + " that holds " + what + " is not there; plug it in, or move them to "
               "another drive under Settings, Storage (with the drive gone, that only switches to its folders)";
    }
    return "";
}

// One request that may write into the models' or LoRAs' folders (method m, app path p): enter() says
// why it may not run, or counts it until the guard ends.
class FolderWrite {
  public:
    std::string enter(const std::string & m, const std::string & p) {
        if (m == "GET" || p == "storage/move" || p == "storage/copy" || p == "storage/restore") {
            return "";
        }
        if (p == "models/active") {
            // a switch writes no file: a copy or a load back lets it run (a move does not, nor ask_switch)
            const std::string job = mover().running_mode();
            if (job == "copy" || job == "restore") {
                return "";
            }
        }
        const bool models = p.rfind("models", 0) == 0 || p.rfind("uploads/models/", 0) == 0;
        const bool loras  = p.rfind("loras", 0) == 0 || p.rfind("uploads/loras/", 0) == 0;
        const bool files  = models || loras;
        const bool download = m == "POST" && (p == "downloads" || (p.rfind("downloads/", 0) == 0 && p.size() > 16 &&
                                                                     p.compare(p.size() - 6, 6, "/retry") == 0));
        std::lock_guard<std::mutex> lock(g_move_gate);
        const std::string           why = storage_refusal_locked(models, loras, download);
        if (why.empty() && files) {
            g_folder_writes++;
            counted_ = true;
        }
        return why;
    }
    ~FolderWrite() {
        if (counted_) {
            std::lock_guard<std::mutex> lock(g_move_gate);
            g_folder_writes--;
        }
    }

  private:
    bool counted_ = false;
};

// Makes the library entry `id` the active model and has the server started
// again with it, once the request that asks has been answered (models/active,
// and A1111's options). The HTTP status; the body in out.
int ask_switch(const std::string & id, std::string & out) {
    ModelEntry  entry;
    std::string error;
    if (!library().find(id, entry, error)) {
        out = error_json(error, "model_not_found");
        return 404;
    }
    // Only a part of a model (a diffusion model without its text encoder, a
    // text encoder, a VAE): sd.cpp would stop while reading it, without a word.
    const std::string part = part_reason(entry);
    if (!part.empty()) {
        std::printf("ps5sd: switch to %s refused: %s\n", entry.id.c_str(), part.c_str());
        out = error_json(part, "model_part");
        return 422;
    }
    // A weight format sd.cpp cannot run on the PS5 (NVFP4, torchao, ComfyUI INT8): it would stop while
    // reading the file, draw noise, or end the title (INT8 on the CPU: SIGBUS, CONSOLE.md 2026-11-22).
    const std::string format = format_reason(entry);
    if (!format.empty()) {
        std::printf("ps5sd: switch to %s refused: %s\n", entry.id.c_str(), format.c_str());
        out = error_json(format, "model_format");
        return 422;
    }
    if (g_quit_requested) {
        out = error_json("the app is stopping", "stopping");
        return 409;
    }
    if (mover().running_mode() == "move") {
        out = error_json("the models and LoRAs are being moved to another drive; switch when the move is done", "conflict");
        return 409;
    }
    if (g_switching) {
        out = error_json("the server is switching the model; wait until GET /ps5sd/v1/app/models says it is done",
                         "switching");
        return 409;
    }
    set_load_error("", "");  // a new try: the last failure is old news
    if (entry.id == loaded_id()) {
        out = models_json(library(), entry.id, entry.id, false);
        return 200;
    }
    // A preset with the same model arguments as the loaded one: the server has
    // the model ready, so no restart. Its settings become the server's request
    // defaults at run time (apply_preset_settings).
    {
        ModelEntry  loaded;
        std::string ignored;
        const std::string current = loaded_id();
        if (!current.empty() && !g_standby && library().find(current, loaded, ignored) && loaded.args == entry.args) {
            if (!write_active_model(entry.id)) {
                out = error_json("could not write /data/PS5SD/model.txt");
                return 500;
            }
            apply_preset_settings(&entry);
            {
                std::lock_guard<std::mutex> lock(g_model_mutex);
                g_loaded_id = entry.id;
                g_good_id   = entry.id;
            }
            g_status.set_model(entry.name);
            std::printf("ps5sd: %s uses the loaded model; no restart\n", entry.id.c_str());
            publish_model_state();
            out = models_json(library(), entry.id, entry.id, false);
            return 200;
        }
    }
    if (!write_active_model(entry.id)) {
        out = error_json("could not write /data/PS5SD/model.txt");
        return 500;
    }
    std::printf("ps5sd: switch to %s asked for\n", entry.id.c_str());
    {
        std::lock_guard<std::mutex> lock(g_switch_mutex);
        g_switching      = true;
        g_switch_pending = true;
    }
    g_switch_cv.notify_all();
    publish_model_state();
    out              = models_json(library(), entry.id, loaded_id(), true);
    return 202;
}

// For a client that asked for the model id and waits until it has loaded (A1111's
// options, the "model" of an OpenAI request), once ask_switch() answered 202, or
// 409 while a switch runs: the HTTP status and body. 200 when id is loaded then;
// 500 load_failed with the reason when it did not load (the server went back to
// the last model that worked); 504 timeout after kSwitchWaitSeconds.
int wait_for_switch(const std::string & id, std::string & out) {
    bool ended;
    {
        std::unique_lock<std::mutex> lock(g_switch_mutex);
        ended = g_switch_cv.wait_for(lock, std::chrono::seconds(kSwitchWaitSeconds), [] {
            return (!g_switching && !g_switch_pending) || g_quit_requested || g_server_done;
        });
    }
    if (loaded_id() == id) {
        out = "{}";
        return 200;
    }
    if (!ended) {
        out = error_json("the model is still loading after " + std::to_string(kSwitchWaitSeconds) +
                             " s; GET /ps5sd/v1/app/models says when it is done",
                         "timeout");
        return 504;
    }
    if (g_quit_requested || g_server_done) {
        out = error_json("the app is stopping", "stopping");
        return 503;
    }
    const std::string message = load_error_message(id);
    out = error_json(message.empty() ? id + " did not load" : message, "load_failed");
    return 500;
}

// Switches to id and waits for it (wait_for_switch). A switch that runs already
// is waited for first, then id is asked for (it may be the one that loaded).
int switch_and_wait(const std::string & id, std::string & out) {
    int status = ask_switch(id, out);
    if (status == 409 && g_switching) {
        wait_for_switch(id, out);
        status = ask_switch(id, out);
    }
    if (status == 202) {
        status = wait_for_switch(id, out);
    }
    if (status == 200) {
        out = "{}";
    }
    return status;
}

// The model A1111 clients see: the one loaded, or while a switch runs (or
// before the first load) the one model.txt names, as a library id.
std::string current_checkpoint() {
    const std::string loaded = loaded_id();
    if (!loaded.empty() && !g_switching) {
        return loaded;
    }
    const auto  active = read_lines(kModel);
    ModelEntry  entry;
    std::string ignored;
    if (active.empty()) {
        return {};
    }
    return library().find(active[0], entry, ignored) ? entry.id : active[0];
}

// The size of a regular file, 0 when there is none.
uint64_t regular_file_bytes(const std::string & path) {
    struct stat s;
    return stat(path.c_str(), &s) == 0 && S_ISREG(s.st_mode) ? (uint64_t) s.st_size : 0;
}

// Why a run with these LoRAs does not start on the loaded model, "" when it may (lora_memory_check in
// mem_fit.hpp). The server hands over the LoRAs' paths as sd.cpp resolved them (resolved); the fit request
// names files in loras_dir() as the web UI lists them, which may not leave that folder. LoRAs that sd.cpp merges
// into the weights take no memory of their own. A size that cannot be read counts as 0; the run's check logs it.
std::string lora_memory_refusal(const std::vector<std::string> & loras, bool resolved) {
    if (loras.empty()) {
        return "";
    }
    const std::string id = loaded_id();
    ModelEntry        entry;
    std::string       ignored;
    if (id.empty() || !library().find(id, entry, ignored)) {
        return "";
    }
    std::vector<std::string> files;
    for (const std::string & l : loras) {
        files.push_back(resolved ? l : lora_path_in(loras_dir(), l));
    }
    std::vector<std::string> unreadable;
    const std::string        why = lora_memory_check(entry.args, files, (uint64_t) sceKernelGetDirectMemorySize(),
                                                     regular_file_bytes, unreadable);
    for (size_t i = 0; resolved && i < unreadable.size(); i++) {  // the run's check, not every fit hint
        const std::string & u = unreadable[i];
        std::printf("ps5sd: memory check: no size for %s, counted as 0\n", u.empty() ? "(a LoRA outside the LoRA folder)" : u.c_str());
    }
    return why;
}

}  // namespace

// sd-server's activity hooks (server_hooks.h), called around every request's
// generation. Defined here, in an object of the link and not in an archive:
// inside the link's archive group lld could take the server's weak no-ops
// instead. The server sets its own progress and log callbacks, so the
// progress reaches the app only through these.

// A run whose LoRAs stay next to the weights and leave too little memory does not start: PS5SD ended in
// the first step of Krea 2 Turbo Q4_K_M with a LoRA of 1.56 GB (mem_fit.hpp, patches/sdcpp/0090). The
// server then fails the job with this reason and calls sd_activity_job_end, which shows it.
extern "C" int sd_activity_job_allowed(const char * kind, const char * const * loras, int lora_count, char * reason,
                                       size_t reason_size) {
    std::vector<std::string> paths;
    for (int i = 0; i < lora_count; i++) {
        if (loras[i] != nullptr && loras[i][0] != '\0') {
            paths.push_back(loras[i]);
        }
    }
    const std::string why = lora_memory_refusal(paths, true);
    if (why.empty()) {
        return 1;
    }
    std::printf("ps5sd: request %s refused: %s\n", kind, why.c_str());
    std::snprintf(reason, reason_size, "%s", why.c_str());
    return 0;
}

extern "C" void sd_activity_job_begin(const char * kind, const char * prompt, int w, int h, int steps) {
    std::printf("ps5sd: request %s, %dx%d, %d steps\n", kind, w, h, steps);
    g_job_size = (int64_t) w * h;
    g_status.set_progress(0, steps, 0);
    set_phase("Generating", prompt != nullptr && *prompt != '\0' ? prompt : kind);
}

extern "C" void sd_activity_progress(int step, int steps, float secs) {
    on_progress(step, steps, secs, nullptr);
}

// The image being denoised, for the screen's live preview; only called when
// the request asked for previews. The no-display build has nothing to show it on.
extern "C" void sd_activity_preview(const uint8_t * rgb, int w, int h) {
#ifndef PS5SD_NO_DISPLAY
    g_status.set_preview(rgb, w, h);
#else
    (void) rgb;
    (void) w;
    (void) h;
#endif
}

// The settings file, read once at the start; a missing or broken file leaves
// the defaults.
void load_settings() {
    std::ifstream      in(kSettings, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    std::string error;
    if (!text.str().empty() && !apply_settings(text.str(), g_settings, error)) {
        std::printf("ps5sd: %s: %s; using the defaults\n", kSettings, error.c_str());
    }
    g_status.set_tv_images(g_settings.tv_images);
    g_console.set_fan(g_settings.fan, g_settings.fan_target);
}

// Writes the settings to a temporary file and renames it over the old one.
bool save_settings(const AppSettings & settings) {
    const std::string tmp = std::string(kSettings) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << settings_json(settings) << "\n";
        if (!out.good()) {
            return false;
        }
    }
    return std::rename(tmp.c_str(), kSettings) == 0;
}

// The API key the TV shows: the key, unless there is none or the setting
// hides it. Called with the key and the settings as they are now.
void show_api_key(const std::string & key, const AppSettings & settings) {
    g_status.set_api_key(settings.tv_api_key ? api_key_groups(key) : std::string());
}

// The key from api-key.txt, read once at the start; no file: no key.
void load_api_key() {
    const auto lines = read_lines(kApiKey);
    const std::string key = lines.empty() ? std::string() : lines[0];
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        g_api_key = key;
    }
    sd_server_set_api_key(key.c_str());
    std::printf("ps5sd: API key %s\n", key.empty() ? "off" : "on");
    show_api_key(key, g_settings);
}

// A new key in api-key.txt (written to a temporary file and renamed), or
// none (the file deleted); the server needs it from the next request on.
// False with an error when the key cannot be made or written.
bool set_api_key(bool on, std::string & error) {
    std::string key;
    if (on) {
        unsigned char bytes[32];
        if (!random_bytes(bytes, sizeof(bytes))) {
            error = "no random source for a key";
            return false;
        }
        key = api_key_from_bytes(bytes, sizeof(bytes));
        const std::string tmp = std::string(kApiKey) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out << key << "\n";
            if (!out.good()) {
                error = std::string("could not write ") + kApiKey;
                return false;
            }
        }
        if (std::rename(tmp.c_str(), kApiKey) != 0) {
            error = std::string("could not write ") + kApiKey + ": " + std::strerror(errno);
            return false;
        }
    } else if (::unlink(kApiKey) != 0 && errno != ENOENT) {
        error = std::string("could not delete ") + kApiKey + ": " + std::strerror(errno);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        g_api_key = key;
    }
    sd_server_set_api_key(key.c_str());
    std::printf("ps5sd: API key %s\n", on ? "set to a new one" : "off");
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    show_api_key(key, g_settings);
    return true;
}

// The app's routes under /ps5sd/v1/app/ (patches/sdcpp/0054), on the
// server's HTTP threads:
//   GET  models         the library, the active model and the loaded one
//   POST models/active  {"id": "..."}: make it the active model and start the
//                       server again with it (202, with the library as GET
//                       gives it); the switch happens once this request has
//                       been answered, after the job that runs, if any.
//   DELETE models/<id>  delete a preset with its files, or a checkpoint
//                       (ModelLibrary::remove); 409 for the model in use.
//   compat/sd-models, compat/options (GET, POST), compat/models: the A1111
//                       and OpenAI model routes (patches/sdcpp/0055), from
//                       the library; POST options with sd_model_checkpoint
//                       switches like models/active.
//   catalog, downloads, downloads/<id>, hf/search: the model downloader
//                       (downloader.hpp), which runs on its own threads and
//                       keeps going while the server restarts.
//   gallery (POST)      {"image": "<base64 PNG>"}: an image the web UI made,
//                       saved to outputs (201 {"saved": "<name>"}).
//   gallery/labels (GET) {"labels": {"<file>": {"title", "tags", "fav"}},
//                       "favourites": true}; (POST) {"name": "<file>",
//                       "title": "...", "tags": [...], "fav": bool}: a file's
//                       name and tags, or its favourite mark (a body with only
//                       "fav" leaves the name and tags), (gallery_labels.hpp),
//                       answered with {"name", "title", "tags", "fav"} as kept.
//   prompts (GET)       {"prompts": [{"id", "prompt", "negative", "model",
//                       "time"}]}: the last 50 prompts of the web UI, newest
//                       first; (POST) {"prompt", "negative", "model"} adds one
//                       (a repeat moves to the front; 201 with the entry);
//                       prompts/<id> (DELETE) removes one, prompts (DELETE)
//                       empties the list (prompt_history.hpp).
//   promptbooks (GET)   {"books": [{"name", "time", "entries": [{"id",
//                       "prompt", "negative"}]}]}: the prompt collections of
//                       the web UI; (POST) {"name", "entries": [...]} makes
//                       one (201 with it, 409 when the name is taken, 400
//                       for a bad name, 400 too_many over 200 collections or
//                       2000 entries). promptbooks/<name> (GET) one, (POST)
//                       {"name": "<new>"} and/or {"entries": [...]} renames
//                       it and/or replaces its entries (ids from 1), (DELETE)
//                       removes it ({"deleted": "<name>"}). Names match
//                       without regard to case. promptbooks/<name>/entries
//                       (POST) {"prompt", "negative"} adds an entry (201;
//                       makes the collection; the same entry there already:
//                       200 with it); promptbooks/<name>/entries/<id> (POST)
//                       {"prompt"} and/or {"negative"} changes one, (DELETE)
//                       removes it ({"deleted": <id>}) (prompt_books.hpp).
//   prompts/expand (POST) {"prompt", "negative_prompt", "lora": [{"path",
//                       "multiplier"}], "count": 1 to 100, "seed"}: expands
//                       {a|b}, __name__ (a random entry of a collection) and
//                       __lora__ (the trigger words of the LoRAs, or of the
//                       prompt's <lora:NAME:w> tags) as the web UI does:
//                       {"template", "negative_template", "items": [{"prompt",
//                       "negative_prompt"}], "unknown": [...]}; the same seed
//                       gives the same items (prompt_expand.hpp).
//   gallery/keep (POST) {"name": "tmp_<file>"}: keeps an image made with
//                       "temporary" ({"kept": "<file>"}).
//   gallery/copy (POST) {"to": "usb0", "names": [...]}: copies gallery files
//                       (all without names) to /mnt/<to>/PS5SD/ (202, 409 while
//                       one runs); (GET) {"state": "idle"|"copying"|"done"|
//                       "failed", "to", "done", "total", "skipped", "bytes",
//                       "error"} (usb_copy.hpp).
//   storage (GET)       {"console": {"path", "total", "free"}, "used": {"models",
//                       "loras", "gallery", "upscalers", "presets"}, "usb": [{"id",
//                       "path", "total", "free"}], "models_on", "loras_on",
//                       "drives": [{"id", "kind", "path", "free", "has"}]} (storage.hpp).
//   storage/move, storage/copy, storage/restore (POST): move the models or LoRAs
//                       to a drive, copy them and the presets to one (a backup),
//                       or load such a copy back (model_move.hpp); (GET) the
//                       state of the one that runs or ran last, (DELETE) stops it.
//   icon.png, manifest.webmanifest (GET): the title's icon and the web
//                       manifest (pwa.hpp), open without the API key.
//   tags (GET)          {"files": [...], "tags": n}: the tag files in
//                       /data/PS5SD/tags; (POST) {"q": "...", "limit": n}:
//                       {"tags": [{"tag", "count", "alias"}]}, the tags that
//                       start with q (prompt_tags.hpp).
//   loras (GET)         {"loras": [{"name", "path", "bytes", "family", and where known "trigger",
//                       "weight", "base", "preview", "info", "lookup"}]}; loras/<path> (DELETE)
//                       also deletes the LoRA's info file and preview.
//   loras/info/<path> (GET, POST), loras/preview/<path> (GET, POST), loras/lookup/<path> (POST),
//                       tokens (GET, POST): what is known about a LoRA, its preview image (POST
//                       sets an example image as it), the lookup on Civitai or Hugging Face, and
//                       the token files of both (lora_info.hpp; the lookup, POST preview and the
//                       tokens are the downloader's).
//   models/info/<path> (GET, POST), models/preview/<path> (GET, POST), models/lookup/<path>
//                       (POST): the same for a model file; <path> is its "model_path" in GET
//                       models. DELETE models/<id> also deletes the info file and preview of
//                       each model file it deletes.
//   upscalers (GET), upscalers/<file> (DELETE): the upscaler models in
//                       /data/PS5SD/upscalers.
//   settings (GET, POST) the app's settings (AppSettings): {"tv_images": bool,
//                       "tv_api_key": bool, "image_metadata": bool,
//                       "usb_copy": "" or "usb0" to "usb7", ...}.
//   auth (GET), auth/enable, auth/disable (POST): the API key; enable makes
//                       a new one (also when there is one).
//   presets (POST), presets/<id> (GET, POST, DELETE): saved presets, the
//                       variants of a model (ModelLibrary::create_preset).
//   console (GET)       the console's temperature, power, fan and load, now,
//                       the last 2 minutes and the last hour (console_stats.hpp).
// GET docs/<name>: docs/MODELS.md or docs/API.md, which the title carries,
// for the web UI's Help tab, and openapi.json (GET openapi.json).
int doc_request(const std::string & name, char ** out_body, size_t * out_len, const char ** content_type) {
    std::string out;
    int         status = 404;
    *content_type      = "application/json";
    if (name == "MODELS.md" || name == "API.md" || name == "openapi.json") {
        std::ifstream      in(std::string(kDocs) + "/" + name, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        out = text.str();
        if (!out.empty()) {
            status        = 200;
            *content_type = name == "openapi.json" ? "application/json" : "text/markdown; charset=utf-8";
        }
    }
    if (status != 200) {
        out = error_json("no doc " + name);
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    return status;
}

// PUT uploads/<kind>/<name>: a file from the web UI (upload.hpp).
extern "C" int sd_app_upload(const char * path, uint64_t length, sd_app_reader read, void * read_ctx,
                             char ** out_body, size_t * out_len, const char ** content_type) {
    const std::string p = path;
    if (p.rfind("uploads/", 0) != 0) {
        return 0;
    }
    std::string out;
    int         status;
    FolderWrite       folder_write;
    const std::string why = folder_write.enter("POST", p);
    if (g_quit_requested) {
        out    = error_json("the app is stopping", "stopping");
        status = 503;
    } else if (!why.empty()) {
        out    = error_json(why, "conflict");
        status = 409;
    } else {
        const UploadReader reader = [&](const std::function<bool(const char *, size_t)> & sink) {
            struct Ctx {
                const std::function<bool(const char *, size_t)> * sink;
            } ctx{ &sink };
            return read(
                       read_ctx,
                       [](void * c, const char * data, size_t n) -> int {
                           return (*static_cast<Ctx *>(c)->sink)(data, n) ? 1 : 0;
                       },
                       &ctx) != 0;
        };
        status = upload_file(UploadDirs{ models_dir(), loras_dir(), kEmbeddings, kPresets, kUpscalers, kTags }, p.substr(8), length, reader,
                             out);
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    *content_type = "application/json";
    return status;
}

// A POST body that is a JSON object with "text" (POST presets: a preset from its file, not a variant).
static bool body_has_text(const char * body, size_t len) {
    if (body == nullptr) {
        return false;
    }
    const nlohmann::json j = nlohmann::json::parse(std::string(body, len), nullptr, false);
    return j.is_object() && j.contains("text");
}

// The prompt collections: promptbooks, promptbooks/<name>, promptbooks/<name>/entries and
// promptbooks/<name>/entries/<id> (prompt_books.hpp). Answers the status, or 0 when the route is not one of these.
static int promptbooks_route(const std::string & m, const std::string & p, const std::string & text, std::string & out) {
    if (p != "promptbooks" && p.rfind("promptbooks/", 0) != 0) {
        return 0;
    }
    std::vector<std::string> seg;  // "promptbooks", <name>, "entries", <id>
    for (size_t at = 0;;) {
        const size_t next = p.find('/', at);
        seg.push_back(p.substr(at, next == std::string::npos ? std::string::npos : next - at));
        if (next == std::string::npos) {
            break;
        }
        at = next + 1;
    }
    const size_t n = seg.size();
    if (n > 4 || (n >= 2 && seg[1].empty()) || (n >= 3 && seg[2] != "entries") || (n == 4 && seg[3].empty())) {
        return 0;
    }
    const bool is_get = m == "GET", is_post = m == "POST", is_delete = m == "DELETE";
    const bool known  = (n == 1 && (is_get || is_post)) || (n == 2 && (is_get || is_post || is_delete)) || (n == 3 && is_post) ||
                       (n == 4 && (is_post || is_delete));
    if (!known) {
        return 0;
    }
    const auto bad = [&](const std::string & why) {
        out = error_json(why);
        return 400;
    };
    const std::string name = n > 1 ? seg[1] : std::string();
    int64_t           id   = 0;
    if (n == 4) {
        if (seg[3].size() > 15 || seg[3].find_first_not_of("0123456789") != std::string::npos) {
            return bad("not an entry id: " + seg[3]);
        }
        id = std::stoll(seg[3]);
    }
    nlohmann::json body_json;
    if (is_post) {
        body_json = nlohmann::json::parse(text, nullptr, false);
        if (!body_json.is_object()) {
            return bad("the body must be a JSON object");
        }
    }
    // a string field: 0 absent, 1 a string, -1 of the wrong type
    const auto field = [&](const char * key, std::string & value) {
        if (!body_json.contains(key)) {
            return 0;
        }
        if (!body_json[key].is_string()) {
            return -1;
        }
        value = body_json[key].get<std::string>();
        return 1;
    };
    nlohmann::json   result;
    std::string      error;
    PromptBookStatus st = PromptBookStatus::Ok;
    int              ok = 200;
    if (n == 1 && is_get) {
        out = g_books.list_json();
        return 200;
    } else if (n == 1) {
        std::string                  book_name;
        std::vector<PromptBookEntry> entries;
        if (field("name", book_name) != 1) {
            return bad("the body needs \"name\" (a string)");
        }
        if (body_json.contains("entries") && !PromptBooks::parse_entries(body_json["entries"], entries, error)) {
            return bad(error);
        }
        st = g_books.create(book_name, entries, result, error);
        ok = 201;
    } else if (n == 2 && is_get) {
        st = g_books.get(name, result, error);
    } else if (n == 2 && is_post) {
        std::string                  new_name;
        std::vector<PromptBookEntry> entries;
        const int                    has_name    = field("name", new_name);
        const bool                   has_entries = body_json.contains("entries");
        if (has_name < 0) {
            return bad("\"name\" must be a string");
        }
        if (has_entries && !PromptBooks::parse_entries(body_json["entries"], entries, error)) {
            return bad(error);
        }
        if (has_name == 0 && !has_entries) {
            return bad("the body needs \"name\" and/or \"entries\"");
        }
        st = g_books.update(name, has_name == 1 ? &new_name : nullptr, has_entries ? &entries : nullptr, result, error);
    } else if (n == 2) {
        std::string spelled = name;
        st                  = g_books.remove_book(spelled, error);
        result              = nlohmann::json{ { "deleted", spelled } };
    } else if (n == 3) {
        std::string prompt, negative;
        if (field("prompt", prompt) != 1) {
            return bad("the body needs \"prompt\" (a string)");
        }
        if (field("negative", negative) < 0) {
            return bad("\"negative\" must be a string");
        }
        st = g_books.add_entry(name, prompt, negative, result, error);
        ok = st == PromptBookStatus::Created ? 201 : 200;  // Ok: the same entry was there
    } else if (is_post) {
        std::string prompt, negative;
        const int   has_prompt = field("prompt", prompt), has_negative = field("negative", negative);
        if (has_prompt < 0 || has_negative < 0) {
            return bad("\"prompt\" and \"negative\" must be strings");
        }
        if (has_prompt == 0 && has_negative == 0) {
            return bad("the body needs \"prompt\" and/or \"negative\"");
        }
        st = g_books.edit_entry(name, id, has_prompt == 1 ? &prompt : nullptr, has_negative == 1 ? &negative : nullptr, result, error);
    } else {
        st     = g_books.remove_entry(name, id, error);
        result = nlohmann::json{ { "deleted", id } };
    }
    if (st == PromptBookStatus::Ok || st == PromptBookStatus::Created) {
        out = result.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        return ok;
    }
    out = error_json(error, st == PromptBookStatus::TooMany ? "too_many" : "");
    return st == PromptBookStatus::NotFound ? 404 : st == PromptBookStatus::Conflict ? 409 : st == PromptBookStatus::WriteFailed ? 500 : 400;
}

// POST prompts/expand: the web UI's expansion (prompt_expand.hpp) for API clients. 0 when it is not this route.
static int prompts_expand_route(const std::string & m, const std::string & p, const std::string & text, std::string & out) {
    if (m != "POST" || p != "prompts/expand") {
        return 0;
    }
    const auto bad = [&](const std::string & why) {
        out = error_json(why);
        return 400;
    };
    const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
    if (!j.is_object()) {
        return bad("the body must be a JSON object");
    }
    // "books": each item is a random entry of these collections together, instead of a typed prompt
    const bool               has_books = j.contains("books");
    std::vector<std::string> book_names;
    if (has_books) {
        if (j.contains("prompt")) {
            return bad("give \"prompt\" or \"books\", not both");
        }
        if (!j["books"].is_array() || j["books"].empty() || j["books"].size() > PromptBooks::kMaxBooks) {
            return bad("\"books\" is a list of 1 to 200 collection names");
        }
        for (const auto & b : j["books"]) {
            if (!b.is_string() || b.get<std::string>().empty() || b.get<std::string>().size() > PromptBooks::kMaxName) {
                return bad("each item of \"books\" is the name of a collection");
            }
            book_names.push_back(b.get<std::string>());
        }
    } else if (!j.contains("prompt") || !j["prompt"].is_string()) {
        return bad("the body needs \"prompt\" (a string) or \"books\" (a list of collection names)");
    }
    if (j.contains("negative_prompt") && !j["negative_prompt"].is_string()) {
        return bad("\"negative_prompt\" must be a string");
    }
    const std::string prompt = has_books ? std::string() : j["prompt"].get<std::string>();
    const std::string negative = j.value("negative_prompt", std::string());
    if (!has_books && prompt.find_first_not_of(" \t\r\n") == std::string::npos) {
        return bad("the prompt is empty");
    }
    if (prompt.size() > PromptBooks::kMaxText || negative.size() > PromptBooks::kMaxText) {
        return bad("a prompt is at most 8000 bytes");
    }
    int64_t count = 1;
    if (j.contains("count")) {
        if (!j["count"].is_number_integer() || j["count"].get<int64_t>() < 1 || j["count"].get<int64_t>() > 100) {
            return bad("count is a whole number from 1 to 100");
        }
        count = j["count"].get<int64_t>();
    }
    uint64_t seed = 0;
    if (j.contains("seed")) {
        if (!j["seed"].is_number_integer()) {
            return bad("seed must be a whole number");
        }
        seed = static_cast<uint64_t>(j["seed"].get<int64_t>());
    } else {
        std::random_device rd;
        seed = (static_cast<uint64_t>(rd()) << 32) ^ rd();
    }
    std::string error;
    const auto  triggers_of = [](const std::string & file) { return sidecar_triggers(read_sidecar(std::string(loras_dir()) + "/" + file)); };
    LoraSource  source;
    const bool  has_lora = j.contains("lora");
    if (!collect_lora_job(has_lora ? j["lora"] : nlohmann::json(), has_lora, prompt, triggers_of, source, error)) {
        return bad(error);
    }
    // every installed LoRA, for __lora:NAME__ (read when a prompt needs it)
    source.installed = [triggers_of]() {
        std::vector<LoraEntry> all;
        const nlohmann::json   list = nlohmann::json::parse(loras_json(loras_dir()), nullptr, false);
        if (list.is_object() && list.contains("loras") && list["loras"].is_array()) {
            for (const auto & l : list["loras"]) {
                if (l.is_object() && l.contains("path") && l["path"].is_string()) {
                    const std::string path = l["path"].get<std::string>();
                    all.push_back({ lora_key(path), triggers_of(path) });
                }
            }
        }
        return all;
    };
    const PromptBookMap books = g_books.entries_by_name();
    PromptRng           rng(seed);
    PromptExpander      expander(books, std::move(source), rng);
    nlohmann::json      items = nlohmann::json::array();
    if (has_books) {
        // each item has its own template: the entry it took
        for (int64_t i = 0; i < count; i++) {
            PromptExpansion e;
            std::string     t, nt;
            if (!expander.expand_books(book_names, negative, e, t, nt)) {
                return bad("none of the collections in \"books\" has an entry");
            }
            items.push_back({ { "prompt", e.prompt }, { "negative_prompt", e.negative }, { "template", t }, { "negative_template", nt } });
        }
        out = nlohmann::json{ { "items", items }, { "unknown", expander.unknown() } }.dump(-1, ' ', false,
                                                                                          nlohmann::json::error_handler_t::replace);
        return 200;
    }
    for (int64_t i = 0; i < count; i++) {
        const PromptExpansion e = expander.expand(prompt, negative);
        items.push_back({ { "prompt", e.prompt }, { "negative_prompt", e.negative } });
    }
    out = nlohmann::json{ { "template", prompt }, { "negative_template", negative }, { "items", items }, { "unknown", expander.unknown() } }
              .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
    return 200;
}

extern "C" int sd_app_request(const char * method, const char * path, const char * body, size_t body_len,
                              char ** out_body, size_t * out_len, const char ** content_type) {
    const std::string m = method;
    const std::string p = path;
    if (m == "GET" && p.rfind("docs/", 0) == 0) {
        return doc_request(p.substr(5), out_body, out_len, content_type);
    }
    // The OpenAPI description of every route (ps5/app/openapi.json; open without
    // the API key, patches/sdcpp/0081).
    if (m == "GET" && p == "openapi.json") {
        return doc_request("openapi.json", out_body, out_len, content_type);
    }
    std::string       out;
    const char *      ctype = "application/json";
    // The downloader's routes (downloader.hpp: catalog, downloads, hf/search);
    // it catches its own errors.
    int status = 0;
    FolderWrite folder_write;  // counted while this request runs
    if (const std::string why = folder_write.enter(m, p); !why.empty()) {
        out    = error_json(why, "conflict");
        status = 409;
    } else {
        status = downloader_route(m, p, body != nullptr ? std::string(body, body_len) : std::string(), out);
    }
    // The prompt collections and the expansion (written out so scripts/check-openapi.py sees the routes).
    if (status <= 0 && ((m == "GET" && p == "promptbooks") || (m == "POST" && p == "promptbooks") ||
                        (m == "POST" && p == "prompts/expand"))) {
        const std::string text = body != nullptr ? std::string(body, body_len) : std::string();
        status                 = promptbooks_route(m, p, text, out);
        if (status <= 0) {
            status = prompts_expand_route(m, p, text, out);
        }
    }
    if (status <= 0 && (m == "GET" || m == "POST" || m == "DELETE") && p.rfind("promptbooks/", 0) == 0) {
        status = promptbooks_route(m, p, body != nullptr ? std::string(body, body_len) : std::string(), out);
    }
    if (status > 0) {
        // answered
    } else if (m == "GET" && p == "models/files") {
        out    = model_files_json(models_dir());
        status = 200;
    } else if (m == "GET" && p.rfind("models/info/", 0) == 0) {
        status = model_info_get(models_dir(), p.substr(12), catalog_source(p.substr(12), models_dir()), out);
    } else if (m == "POST" && p.rfind("models/info/", 0) == 0) {
        status = model_info_post(models_dir(), p.substr(12), catalog_source(p.substr(12), models_dir()),
                                 body != nullptr ? std::string(body, body_len) : std::string(), out);
    } else if (m == "GET" && p.rfind("models/preview/", 0) == 0) {
        std::string type;
        status = model_preview_get(models_dir(), p.substr(15), out, type);
        ctype  = status == 200 ? (type == "image/png" ? "image/png" : type == "image/webp" ? "image/webp" : "image/jpeg")
                               : "application/json";
    } else if (m == "GET" && p == "models") {
        const auto active = read_lines(kModel);
        out    = models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching);
        status = 200;
    } else if (m == "POST" && p == "models/active") {
        const std::string id = id_from_json(std::string(body, body_len));
        if (id.empty()) {
            out    = error_json("the body must be {\"id\": \"<model id>\"}");
            status = 400;
        } else {
            status = ask_switch(id, out);
        }
    } else if (m == "GET" && p == "storage") {
        out    = storage_info_json();
        status = 200;
    } else if (m == "GET" && (p == "storage/move" || p == "storage/copy" || p == "storage/restore")) {
        out    = move_state_json(mover().state());
        status = 200;
    } else if (m == "POST" && (p == "storage/move" || p == "storage/copy" || p == "storage/restore")) {
        status = start_storage_job(p.substr(8), body != nullptr ? std::string(body, body_len) : std::string(), out);
    } else if (m == "DELETE" && (p == "storage/move" || p == "storage/copy" || p == "storage/restore")) {
        mover().cancel();
        out    = move_state_json(mover().state());
        status = 200;
    } else if (m == "GET" && p == "icon.png") {
        std::ifstream      in(kIcon, std::ios::binary);
        std::ostringstream bytes;
        bytes << in.rdbuf();
        uint32_t w = 0, h = 0;
        if (!png_dimensions(bytes.str(), w, h)) {
            out    = error_json(std::string("cannot read ") + kIcon);
            status = 404;
        } else {
            out    = bytes.str();
            ctype  = "image/png";
            status = 200;
        }
    } else if (m == "GET" && p == "manifest.webmanifest") {
        // the icon's real size from its header; no size if it cannot be read
        std::ifstream      in(kIcon, std::ios::binary);
        std::string        head(32, '\0');
        in.read(&head[0], static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<size_t>(in.gcount()));
        uint32_t w = 0, h = 0;
        out    = manifest_json(png_dimensions(head, w, h) ? std::to_string(w) + "x" + std::to_string(h) : std::string());
        ctype  = "application/manifest+json";
        status = 200;
    } else if (m == "GET" && p == "console") {
        out    = g_console.json();
        status = 200;
    } else if (m == "GET" && p == "info") {
        out    = info_json(PS5SD_VERSION, sd_version(), sd_commit());
        status = 200;
    } else if (m == "GET" && p == "compat/sd-models") {
        out    = sd_models_json(library());
        status = 200;
    } else if (m == "GET" && p == "compat/models") {
        out    = openai_models_json(library());
        status = 200;
    } else if (m == "GET" && p == "compat/options") {
        out    = options_json(current_checkpoint());
        status = 200;
    } else if (m == "POST" && p == "compat/options") {
        // A1111 clients switch the model with {"sd_model_checkpoint": title};
        // the other options do not apply here and are ignored. As A1111, this
        // answers once the model has loaded (wait_for_switch).
        const std::string checkpoint = checkpoint_from_options(std::string(body, body_len));
        const std::string id         = checkpoint.empty() ? std::string() : checkpoint_id(library(), checkpoint);
        if (checkpoint.empty()) {
            out    = "{}";
            status = 200;
        } else if (id.empty()) {
            out    = error_json("no model " + checkpoint + "; GET /sdapi/v1/sd-models lists them", "model_not_found");
            status = 404;
        } else {
            status = switch_and_wait(id, out);
        }
    } else if (m == "POST" && p == "compat/model") {
        // The "model" of an OpenAI request (patches/sdcpp/0080): a model of the
        // library is switched to and waited for; any other name runs on the
        // loaded one, as OpenAI clients send their own (dall-e-3, gpt-image-1).
        const nlohmann::json j    = nlohmann::json::parse(std::string(body, body_len), nullptr, false);
        const std::string    name = j.is_object() && j.contains("model") && j["model"].is_string() ? j["model"].get<std::string>() : "";
        const std::string    id   = name.empty() ? std::string() : checkpoint_id(library(), name);
        if (id.empty() || id == loaded_id()) {
            out    = "{}";
            status = 200;
        } else {
            std::printf("ps5sd: an OpenAI request asks for %s\n", id.c_str());
            status = switch_and_wait(id, out);
        }
    } else if (m == "GET" && p == "settings") {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        out    = settings_json(g_settings);
        status = 200;
    } else if (m == "POST" && p == "settings") {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        AppSettings next = g_settings;
        std::string error;
        if (!apply_settings(body != nullptr ? std::string(body, body_len) : std::string(), next, error)) {
            out    = error_json(error);
            status = 400;
        } else if (!save_settings(next)) {
            out    = error_json(std::string("could not write ") + kSettings + ": " + std::strerror(errno));
            status = 500;
        } else {
            g_settings = next;
            g_status.set_tv_images(next.tv_images);
            g_console.set_fan(next.fan, next.fan_target);
            std::lock_guard<std::mutex> key_lock(g_key_mutex);
            show_api_key(g_api_key, next);
            out    = settings_json(next);
            status = 200;
        }
    } else if (m == "GET" && p == "auth") {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        out    = auth_json(g_api_key);
        status = 200;
    } else if (m == "POST" && (p == "auth/enable" || p == "auth/disable")) {
        std::string error;
        if (set_api_key(p == "auth/enable", error)) {
            std::lock_guard<std::mutex> lock(g_key_mutex);
            out    = auth_json(g_api_key);
            status = 200;
        } else {
            out    = error_json(error);
            status = 500;
        }
    } else if (m == "POST" && p == "presets" && body_has_text(body, body_len)) {
        // {"name", "text"}: a new preset from its file (the web UI's Make a preset)
        const nlohmann::json j = nlohmann::json::parse(std::string(body, body_len), nullptr, false);
        std::string          error, id;
        if (!j.contains("name") || !j["name"].is_string() || !j["text"].is_string()) {
            out    = error_json("the body must be {\"name\": \"...\", \"text\": \"<the preset file>\"}");
            status = 400;
        } else if (!library().new_preset(j["name"].get<std::string>(), j["text"].get<std::string>(), id, error)) {
            out    = error_json(error);
            status = 400;
        } else {
            std::printf("ps5sd: new preset %s\n", id.c_str());
            const auto     active = read_lines(kModel);
            nlohmann::json o      = nlohmann::json::parse(
                models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching));
            o["id"] = id;
            out     = o.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            status  = 201;
        }
    } else if (m == "POST" && p == "presets") {
        // {"name", "base", "defaults": {"steps": "10", ...}}: a variant of base
        // (the loaded model when base is left out).
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(),
                                                       nullptr, false);
        std::vector<std::pair<std::string, std::string>> defaults;
        std::string                                      error, id;
        std::string base = j.is_object() && j.contains("base") && j["base"].is_string() ? j["base"].get<std::string>()
                                                                                       : loaded_id();
        if (j.is_object() && j.contains("defaults") && j["defaults"].is_object()) {
            for (const auto & kv : j["defaults"].items()) {
                defaults.emplace_back(kv.key(), kv.value().is_string() ? kv.value().get<std::string>() : kv.value().dump());
            }
        }
        if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) {
            out    = error_json("the body must be {\"name\": \"...\", \"base\": \"<model id>\", \"defaults\": {...}}");
            status = 400;
        } else if (base.empty()) {
            out    = error_json("no model is loaded; name the model as base");
            status = 400;
        } else if (!library().create_preset(j["name"].get<std::string>(), base, defaults, id, error)) {
            out    = error_json(error);
            status = error.rfind("no model", 0) == 0 ? 404 : 400;
        } else {
            std::printf("ps5sd: saved preset %s (base %s)\n", id.c_str(), base.c_str());
            const auto active = read_lines(kModel);
            nlohmann::json o  = nlohmann::json::parse(
                models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching));
            o["id"] = id;
            out     = o.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            status  = 201;
        }
    } else if (p.rfind("presets/", 0) == 0 && (m == "GET" || m == "POST" || m == "DELETE")) {
        const std::string id = p.substr(8);
        std::string       error, text;
        const auto        active = read_lines(kModel);
        if (m == "GET") {
            if (library().read_preset(id, text, error)) {
                out    = nlohmann::json{ { "id", id }, { "text", text } }.dump(-1, ' ', false,
                                                                            nlohmann::json::error_handler_t::replace);
                status = 200;
            } else {
                out    = error_json(error);
                status = 404;
            }
        } else if (m == "POST") {
            // {"text": "..."}: the preset's file, as GET gives it. A change to
            // the loaded model's arguments counts from its next load.
            // {"defaults": {"steps": "10", ...}}: only the "# defaults:" line,
            // the rest of the file stays; the loaded preset's settings follow at once.
            const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(),
                                                           nullptr, false);
            if (j.is_object() && !j.contains("text") && j.contains("defaults") && j["defaults"].is_object()) {
                std::vector<std::pair<std::string, std::string>> defaults;
                for (const auto & kv : j["defaults"].items()) {
                    defaults.emplace_back(kv.key(), kv.value().is_string() ? kv.value().get<std::string>() : kv.value().dump());
                }
                if (!library().update_defaults(id, defaults, error)) {
                    out    = error_json(error);
                    status = error.rfind("no preset", 0) == 0 ? 404 : 400;
                } else {
                    if (id == loaded_id()) {
                        ModelEntry  entry;
                        std::string ignored;
                        if (library().find(id, entry, ignored)) {
                            apply_preset_settings(&entry);
                        }
                    }
                    out    = models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching,
                                         g_standby && !g_switching);
                    status = 200;
                }
            } else if (!j.is_object() || !j.contains("text") || !j["text"].is_string()) {
                out    = error_json("the body must be {\"text\": \"<the preset file>\"} or {\"defaults\": {...}}");
                status = 400;
            } else if (!library().write_preset(id, j["text"].get<std::string>(), error)) {
                out    = error_json(error);
                status = error.rfind("no preset", 0) == 0 ? 404 : 400;
            } else {
                out    = models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching,
                                     g_standby && !g_switching);
                status = 200;
            }
        } else if ((!active.empty() && id == active[0]) || id == loaded_id()) {
            out    = error_json(id + " is in use; switch to another model or preset first", "in_use");
            status = 409;
        } else if (!library().remove_variant(id, error)) {
            out    = error_json(error);
            status = error.rfind("no preset", 0) == 0 ? 404 : 409;
        } else {
            std::printf("ps5sd: deleted preset %s\n", id.c_str());
            out    = models_json(library(), active.empty() ? "" : active[0], loaded_id(), g_switching,
                                 g_standby && !g_switching);
            status = 200;
        }
    } else if (m == "POST" && p == "fit") {
        // An img_gen or vid_gen body: will it fit in memory (mem_fit.hpp)? Nothing runs.
        FitQuery    q;
        std::string error;
        if (!fit_query_from_body(body != nullptr ? std::string(body, body_len) : std::string(), q, error)) {
            out    = error_json(error);
            status = 400;
        } else {
            ModelEntry        entry;
            std::string       ignored;
            const std::string id = loaded_id();
            q.family             = !id.empty() && library().find(id, entry, ignored) ? model_family(entry) : "";
            q.largest_ok         = g_largest_ok;
            q.other_model_before = g_model_loads > 1;
            // LoRAs that leave too little memory: the run would not start (sd_activity_job_allowed)
            const std::string lora_why = lora_memory_refusal(q.loras, false);
            out    = fit_json(q, lora_why.empty() ? check_fit(q) : FitAnswer{ "too_big", lora_why });
            status = 200;
        }
    } else if (m == "GET" && p == "loras") {
        out    = loras_json(loras_dir());
        status = 200;
    } else if (m == "GET" && p.rfind("loras/info/", 0) == 0) {
        status = lora_info_get(loras_dir(), p.substr(11), out);
    } else if (m == "POST" && p.rfind("loras/info/", 0) == 0) {
        status = lora_info_post(loras_dir(), p.substr(11), body != nullptr ? std::string(body, body_len) : std::string(), out);
    } else if (m == "GET" && p.rfind("loras/preview/", 0) == 0) {
        std::string type;
        status = lora_preview_get(loras_dir(), p.substr(14), out, type);
        ctype  = status == 200 ? (type == "image/png" ? "image/png" : type == "image/webp" ? "image/webp" : "image/jpeg")
                               : "application/json";
    } else if (m == "DELETE" && p.rfind("loras/", 0) == 0) {
        // One LoRA file (subfolders as sd-server lists them). A job that
        // uses it has read it already.
        const std::string path = p.substr(6);
        std::string       error;
        if (!valid_dest(path, error)) {
            out    = error_json("not a LoRA file: " + path);
            status = 400;
        } else if (::unlink((std::string(loras_dir()) + "/" + path).c_str()) == 0) {
            // its info file and preview go with it (lora_info.hpp)
            remove_lora_extras(std::string(loras_dir()) + "/" + path);
            out    = loras_json(loras_dir());
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no LoRA " + path);
            status = 404;
        } else {
            out    = error_json("could not delete " + path + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "GET" && p == "upscalers") {
        out    = upscalers_json(kUpscalers);
        status = 200;
    } else if (m == "DELETE" && p.rfind("upscalers/", 0) == 0) {
        // One upscaler file; a running hires fix or upscale has read it already.
        const std::string name = p.substr(10);
        std::string       kind, file, error;
        if (!upload_target("upscalers/" + name, kind, file, error)) {
            out    = error_json("not an upscaler file: " + name);
            status = 400;
        } else if (::unlink((std::string(kUpscalers) + "/" + name).c_str()) == 0) {
            out    = upscalers_json(kUpscalers);
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no upscaler " + name);
            status = 404;
        } else {
            out    = error_json("could not delete " + name + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "POST" && p == "gallery") {
        // An image the web UI made (an inpainting put back together in the
        // page): written to outputs like a generated one.
        std::string png, error;
        if (!png_from_json(body != nullptr ? std::string(body, body_len) : std::string(), png, error)) {
            out    = error_json(error);
            status = 400;
        } else {
            const std::string name = edited_image_name(kOutputs, static_cast<long long>(std::time(nullptr)));
            const std::string path = std::string(kOutputs) + "/" + name;
            std::ofstream     file(path, std::ios::binary | std::ios::trunc);
            file.write(png.data(), static_cast<std::streamsize>(png.size()));
            file.close();
            if (!file) {
                ::unlink(path.c_str());
                out    = error_json("could not write " + path);
                status = 500;
            } else {
                g_status.set_result(path);
                out    = nlohmann::json{ { "saved", name } }.dump();
                status = 201;
            }
        }
    } else if (m == "GET" && p == "tags") {
        out    = g_tags.info_json();
        status = 200;
    } else if (m == "POST" && p == "tags") {
        // {"q": "<what was typed>", "limit": n}: the tags that start with it, the most used first
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        if (!j.is_object() || !j.contains("q") || !j["q"].is_string()) {
            out    = error_json("the body must be {\"q\": \"...\", \"limit\": 10}");
            status = 400;
        } else {
            const int limit = j.contains("limit") && j["limit"].is_number_integer() ? j["limit"].get<int>() : 10;
            out    = TagIndex::hits_json(g_tags.find(j["q"].get<std::string>(), static_cast<size_t>(std::max(1, std::min(50, limit)))));
            status = 200;
        }
    } else if (m == "GET" && p == "gallery/labels") {
        out    = g_labels.all_json();
        status = 200;
    } else if (m == "POST" && p == "gallery/labels") {
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        std::vector<std::string> tags;
        bool                     ok = j.is_object() && j.contains("name") && j["name"].is_string() &&
                  (!j.contains("title") || j["title"].is_string()) && (!j.contains("tags") || j["tags"].is_array()) &&
                  (!j.contains("fav") || j["fav"].is_boolean());
        if (ok && j.contains("tags")) {
            for (const auto & t : j["tags"]) {
                ok = ok && t.is_string();
                if (t.is_string()) {
                    tags.push_back(t.get<std::string>());
                }
            }
        }
        GalleryLabel label;
        std::string  error;
        bool         saved = false;
        if (!ok) {
            out    = error_json("the body must be {\"name\": \"<file>\", \"title\": \"...\", \"tags\": [\"...\"], \"fav\": true}");
            status = 400;
        } else if (!gallery_name_ok(j["name"].get<std::string>())) {
            out    = error_json("not a gallery file: " + j["name"].get<std::string>());
            status = 400;
        } else {
            const std::string file = j["name"].get<std::string>();
            // a body with "fav" and neither "title" nor "tags" is only the star: the name and tags stay
            const bool only_fav = j.contains("fav") && !j.contains("title") && !j.contains("tags");
            saved = only_fav || g_labels.set(file, j.value("title", std::string()), tags, label, error);
            if (saved && j.contains("fav")) {
                saved = g_labels.set_fav(file, j["fav"].get<bool>(), label, error);
            }
            if (!saved) {
                out    = error_json(error);
                status = error.rfind("no file", 0) == 0 ? 404 : 400;
            } else {
                out    = nlohmann::json{ { "name", file }, { "title", label.title }, { "tags", label.tags }, { "fav", label.fav } }.dump(
                    -1, ' ', false, nlohmann::json::error_handler_t::replace);
                status = 200;
            }
        }
    } else if (m == "GET" && p == "prompts") {
        out    = g_prompts.list_json();
        status = 200;
    } else if (m == "POST" && p == "prompts") {
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        const bool           ok = j.is_object() && j.contains("prompt") && j["prompt"].is_string() &&
                        (!j.contains("negative") || j["negative"].is_string()) && (!j.contains("model") || j["model"].is_string());
        nlohmann::json entry;
        std::string    error;
        if (!ok) {
            out    = error_json("the body must be {\"prompt\": \"...\", \"negative\": \"...\", \"model\": \"...\"}");
            status = 400;
        } else if (!g_prompts.add(j["prompt"].get<std::string>(), j.value("negative", std::string()), j.value("model", std::string()),
                                  entry, error)) {
            out    = error_json(error);
            status = error.rfind("could not write", 0) == 0 ? 500 : 400;
        } else {
            out    = entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            status = 201;
        }
    } else if (m == "DELETE" && p == "prompts") {
        out    = nlohmann::json{ { "deleted", g_prompts.clear() } }.dump();
        status = 200;
    } else if (m == "DELETE" && p.rfind("prompts/", 0) == 0) {
        const std::string id_text = p.substr(8);
        const bool        digits  = !id_text.empty() && id_text.size() <= 15 && id_text.find_first_not_of("0123456789") == std::string::npos;
        if (!digits) {
            out    = error_json("not a prompt id: " + id_text);
            status = 400;
        } else if (!g_prompts.remove(std::stoll(id_text))) {
            out    = error_json("no prompt " + id_text);
            status = 404;
        } else {
            out    = nlohmann::json{ { "deleted", std::stoll(id_text) } }.dump();
            status = 200;
        }
    } else if (m == "GET" && p == "gallery/copy") {
        out    = gallery_copier().status_json();
        status = 200;
    } else if (m == "POST" && p == "gallery/copy") {
        // Copies of the gallery on a USB drive, made by the copier's own thread.
        std::string              to, error;
        std::vector<std::string> names;
        if (!parse_copy_request(body != nullptr ? std::string(body, body_len) : std::string(), to, names, error)) {
            out    = error_json(error);
            status = 400;
        } else if (!usb_mounted("/mnt", to)) {
            out    = error_json("no drive is mounted at /mnt/" + to);
            status = 400;
        } else {
            std::string missing;
            for (const std::string & n : names) {
                std::error_code ec;
                if (!std::filesystem::is_regular_file(std::string(kOutputs) + "/" + n, ec)) {
                    missing = n;
                    break;
                }
            }
            bool busy = false;
            if (!missing.empty()) {
                out    = error_json("not a gallery file: " + missing);
                status = 400;
            } else if (!gallery_copier().start(to, names, busy)) {
                out    = error_json(busy ? "a copy is running" : "the app is stopping", busy ? "busy" : "stopping");
                status = busy ? 409 : 503;
            } else {
                out    = gallery_copier().status_json();
                status = 202;
            }
        }
    } else if (m == "POST" && p == "gallery/keep") {
        // An image made with "temporary" (patches/sdcpp/0069) kept after all.
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        std::string          kept, error;
        if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) {
            out    = error_json("the body must be {\"name\": \"tmp_<file>\"}");
            status = 400;
        } else if (!keep_temporary(kOutputs, j["name"].get<std::string>(), kept, error)) {
            out    = error_json(error);
            status = error.rfind("no file", 0) == 0 ? 404 : 409;
        } else {
            out    = nlohmann::json{ { "kept", kept } }.dump();
            status = 200;
        }
    } else if (m == "DELETE" && p.rfind("gallery/", 0) == 0) {
        // One file of the gallery (the PNGs and videos in outputs); the gallery lists
        // that folder on each request, so the file is all there is.
        const std::string name = p.substr(8);
        if (!gallery_name_ok(name)) {
            out    = error_json("not a gallery file: " + name);
            status = 400;
        } else if (::unlink((std::string(kOutputs) + "/" + name).c_str()) == 0) {
            // and what the server keeps for it: the thumbnail, a video's parameters
            ::unlink((std::string(kOutputs) + "/.thumbs/" + name + ".jpg").c_str());
            ::unlink((std::string(kOutputs) + "/.thumbs/" + name + ".txt").c_str());
            g_labels.remove(name);
            out    = "{\"deleted\": \"" + name + "\"}";
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no file " + name);
            status = 404;
        } else {
            out    = error_json("could not delete " + name + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "DELETE" && p.rfind("models/", 0) == 0) {
        // Never the model that is active or loaded, nor a file it uses (a
        // VAE that two presets share stays with the other one).
        const std::string id = p.substr(7);
        // In standby nothing is loaded, so model.txt's model may go too.
        const auto        active = g_standby ? std::vector<std::string>() : read_lines(kModel);
        const std::string loaded = loaded_id();
        std::vector<std::string> keep, deleted, kept;
        std::string              in_use_base;  // the base of the preset in use, if it is a variant
        for (const std::string & in_use : { active.empty() ? std::string() : active[0], loaded }) {
            ModelEntry  entry;
            std::string ignored;
            if (!in_use.empty() && library().find(in_use, entry, ignored)) {
                keep.insert(keep.end(), entry.files.begin(), entry.files.end());
                if (!entry.base.empty()) {
                    in_use_base = entry.base;
                }
            }
        }
        std::string error;
        if (g_switching || g_quit_requested) {
            out    = error_json("the server is switching the model or stopping", g_quit_requested ? "stopping" : "switching");
            status = 409;
        } else if ((!active.empty() && id == active[0]) || id == loaded) {
            out    = error_json(id + " is the model in use; switch to another one first", "in_use");
            status = 409;
        } else if (in_use_base == id) {
            out    = error_json("a preset of " + id + " is in use; switch to another model first", "in_use");
            status = 409;
        } else if (!library().remove(id, keep, deleted, kept, error)) {
            out    = error_json(error);
            status = error.rfind("no model", 0) == 0 || error.rfind("not a model", 0) == 0 ? 404 : 409;
        } else {
            std::printf("ps5sd: deleted model %s (%zu file(s), %zu kept)\n", id.c_str(), deleted.size(), kept.size());
            for (const std::string & f : deleted) {
                // a model file's info file and preview go with it (lora_info.hpp)
                if (is_model_file_name(f.substr(f.rfind('/') + 1))) {
                    remove_model_extras(f);
                }
            }
            out    = removed_json(library(), deleted, kept, active.empty() ? "" : active[0], loaded);
            status = 200;
        }
    } else {
        return 0;
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    *content_type = ctype;
    return status;
}

// The dashboard draws PNGs; a video (vid_gen) is in the gallery, not on the TV.
static bool is_png_path(const std::string & path) {
    if (path.size() <= 4) {
        return false;
    }
    std::string ext = path.substr(path.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".png";
}

extern "C" void sd_activity_job_end(int ok, const char * output_path) {
    log_memory("after a request");
    if (ok && g_job_size > g_largest_ok) {
        g_largest_ok = g_job_size.load();
    }
    if (!ok) {
        // The server's reason for the failure ("Cancelled", out of memory, the
        // last error), when it knows one (patches/sdcpp/0065).
        std::string reason = output_path != nullptr ? output_path : "";
        std::printf("ps5sd: failed: %s\n", reason.empty() ? "reason not known" : reason.c_str());
        if (reason == "Cancelled") {
            set_phase("Ready", "cancelled");  // a stop is no error (AppStatus::classify)
            return;
        }
        const std::string prefix = "Generation failed: ";
        if (reason.compare(0, prefix.size(), prefix) == 0) {
            reason.erase(0, prefix.size());
        }
        set_phase("Generation failed", reason.empty() ? "See /data/PS5SD/app.log" : reason);
        return;
    }
    // The drive the setting usb_copy names, "" when it is off.
    std::string usb_copy;
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        usb_copy = g_settings.usb_copy;
    }
    // One path a line: every image of a batch, in order (patches/sdcpp/0059).
    std::string        first;
    std::istringstream paths(output_path);
    for (std::string path; std::getline(paths, path);) {
        if (!path.empty()) {
            if (is_png_path(path)) {
                g_status.set_result(path);
            }
            if (first.empty()) {
                first = path;
            }
            // to the drive, in the background; "tmp_" files are not kept, so not copied
            const std::string name = path.substr(path.find_last_of('/') == std::string::npos ? 0 : path.find_last_of('/') + 1);
            if (!usb_copy.empty() && copyable_name(name)) {
                gallery_copier().enqueue(usb_copy, name);
            }
        }
    }
    // A stop or a switch asked for during the job goes on once it ends; not ready then.
    if (g_quit_requested || g_switching) {
        return;
    }
    set_phase("Ready", first.empty() ? "image sent" : std::string("saved ") + first);
}

int main(int, char **) {
    mkdir(kDir, 0777);
    for (const char * dir : { kEmbeddings, kPresets, kUpscalers, kTags }) {
        mkdir(dir, 0777);  // uploads, downloads and sd-server's lists expect them
    }
    // Models and LoRAs: on the console, or on the drive storage.txt names. A drive that is not
    // mounted stays their place (nothing is made under its empty mount point), and GET storage says so.
    // The LoRAs can be on another drive than the models (the file's second line).
    const StorageDrives stored = read_storage_drives(kStorage);
    set_storage_root(stored);
    if (g_models_there) {
        mkdir(drive_root(stored.models).c_str(), 0777);
        mkdir(models_dir().c_str(), 0777);
    }
    if (g_loras_there) {
        mkdir(drive_root(stored.loras).c_str(), 0777);
        mkdir(loras_dir().c_str(), 0777);
    }
    // stdout and stderr to a file the PC can fetch over FTP. Both append: with
    // "w", stdout kept its own offset and wrote over what stderr had appended
    // (the start of every error line). The file is emptied first instead.
    if (std::FILE * log = std::fopen(kLog, "w")) {
        std::fclose(log);
    }
    if (std::freopen(kLog, "a", stdout) != nullptr) {
        setvbuf(stdout, nullptr, _IOLBF, 0);
    }
    if (std::freopen(kLog, "a", stderr) != nullptr) {
        setvbuf(stderr, nullptr, _IONBF, 0);
    }
    std::printf("ps5sd: version " PS5SD_VERSION ", stable-diffusion.cpp %s (%s)\n", sd_version(), sd_commit());
    std::printf("ps5sd: models on %s (%s)%s, LoRAs on %s (%s)%s\n", stored.models.c_str(), models_dir().c_str(),
                g_models_there ? "" : ", which is not mounted", stored.loras.c_str(), loras_dir().c_str(),
                g_loras_there ? "" : ", which is not mounted");
    std::set_terminate(on_terminate);
    ggml_set_abort_callback(on_ggml_abort);
    load_settings();
    load_api_key();
    // The images made with "Don't keep on the console" last until the title starts again.
    if (const int dropped = drop_temporary(kOutputs); dropped > 0) {
        std::printf("ps5sd: deleted %d image(s) that were not to be kept\n", dropped);
    }
    for (const std::string & id : update_catalog_presets(kPresets)) {
        std::printf("ps5sd: preset %s updated to the catalog's current settings\n", id.c_str());
    }
    g_console.start(g_status);
    // One device-local heap over the whole pool (RADV splits an APU's 2/3 to
    // 1/3), and a HOME, which a title lacks and libraries look up.
    setenv("radv_enable_unified_heap_on_apu", "true", 1);
    setenv("HOME", kDir, 0);
    // Mesa's shader cache in the app's folder. Mesa looks under $HOME/.cache,
    // and on the console it kept none there: every start compiled every
    // shader again. With the folder named it does (docs/CONSOLE.md).
    setenv("MESA_SHADER_CACHE_DIR", (std::string(kDir) + "/.cache/mesa").c_str(), 0);
    // Driver and backend switches to measure with, one NAME=value a line in
    // env.txt, set before the GPU opens; only the driver's, ggml's, sd's and
    // the app's own (PS5SD_VIDEOOUT).
    for (const auto & line : read_lines(kEnv)) {
        const size_t      eq   = line.find('=');
        const std::string name = line.substr(0, eq == std::string::npos ? 0 : eq);
        bool known = false;
        for (const char * prefix : { "RADV_", "MESA_", "ACO_", "GGML_", "SD_", "PS5SD_" }) {
            known = known || name.rfind(prefix, 0) == 0;
        }
        if (known) {
            setenv(name.c_str(), line.c_str() + eq + 1, 1);
        }
        std::printf("ps5sd: env %s%s\n", line.c_str(), known ? "" : " (ignored)");
    }
    sd_set_log_callback(on_log, nullptr);
    sd_set_progress_callback(on_progress, nullptr);
    std::printf("ps5sd: %s\n", sd_get_system_info());

#ifndef PS5SD_NO_DISPLAY
    // The screen first: it takes from the same memory as the model.
    Display display;
    if (!display.open(1920, 1080)) {
        std::printf("ps5sd: no display\n");
    }
    hui::gfx::Renderer renderer;
    Dashboard          view;
    const bool         ui_ok = renderer.init() && view.load(renderer, kFont);
    std::printf("ps5sd: screen %s\n", ui_ok ? "ready" : "failed");
    // The model and the port the server will use, for the screen before the
    // server has started (the same files server_args() reads), and the
    // console's address (watch_address() keeps it current).
    {
        const ServerConfig config = read_server_config(kModel, kServerArgs, kPort);
        g_status.set_model(config.model);
        g_status.set_port(config.port);
    }
    watch_address();
    view.set_gallery_dir(kOutputs);
    PadInput pad;  // the DualSense: Triangle opens the gallery's slideshow (slideshow.hpp)
    auto last_frame = std::chrono::steady_clock::now();
    const auto render = [&] {
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::chrono::duration<float>(now - last_frame).count();
        pad.poll(view, dt);
        view.update(g_status.snapshot(), dt);
        last_frame = now;
        view.compose(renderer, PS5SD_VERSION);
        display.present(renderer);
    };
    set_phase("Opening the GPU");
    if (ui_ok) {
        render();
        display.swap();
    }
    sceSystemServiceHideSplashScreen();
    notify("PS5SD: starting");
#else
    std::printf("ps5sd: built without a display (PS5SD_NO_DISPLAY): status in this log, klog and notifications\n");
    // Nothing opens the video output in this build. PS5SD_VIDEOOUT=1 in
    // env.txt opens the main one for the system user, in case the shell wants
    // a title to hold one (not seen in PS5LM; see docs/PORTING.md).
    if (const char * v = std::getenv("PS5SD_VIDEOOUT"); v != nullptr && std::string(v) == "1") {
        const int handle = sceVideoOutOpen(255, 0, 0, nullptr);
        std::printf("ps5sd: sceVideoOutOpen: %d (0x%08x)\n", handle, (unsigned) handle);
    }
    sceSystemServiceHideSplashScreen();
    set_phase("Opening the GPU", "version " PS5SD_VERSION ", no display");
#endif

    // The server, or one image with PS5SD_ONESHOT=1 (env.txt). The worker is
    // never joined or detached: the platform's pthread wraps (radv-link.sh)
    // own its stack, and the title never ends on its own.
    const char *          oneshot = std::getenv("PS5SD_ONESHOT");
    const bool            once    = oneshot != nullptr && std::string(oneshot) == "1";
    std::function<void()> work    = once ? generate_once : run_server;
    g_worker_busy                 = !once;  // before the first quit check
    if (!once) {
        // The model downloader, on its own threads, apart from the server:
        // the queue in downloads.json carries on.
        DownloaderConfig dl;
        dl.models_dir         = models_dir();
        dl.loras_dir          = loras_dir();
        dl.roots_there        = g_models_there;
        dl.loras_there        = g_loras_there;
        dl.upscalers_dir      = kUpscalers;
        dl.presets_dir        = kPresets;
        dl.queue_file         = std::string(kDir) + "/downloads.json";
        dl.hf_token_file      = std::string(kDir) + "/hf-token.txt";
        dl.civitai_token_file = std::string(kDir) + "/civitai-token.txt";
        // For measuring (env.txt): PS5SD_DL_CONNECTIONS (16), PS5SD_DL_PIECE_MIB (8).
        if (const char * v = std::getenv("PS5SD_DL_CONNECTIONS"); v != nullptr && std::atoi(v) > 0) {
            dl.connections = std::atoi(v);
        }
        if (const char * v = std::getenv("PS5SD_DL_PIECE_MIB"); v != nullptr && std::atoi(v) > 0) {
            dl.piece_mib = static_cast<unsigned>(std::atoi(v));
        }
        downloader_start(dl);
    }
    start_thread(work);
    watch_quit_file();
    keep_passing_suspend_points();

#ifndef PS5SD_NO_DISPLAY
    // The screen and the quit request until the system closes the title: a
    // title may not return from main or exit.
    for (uint64_t n = 0;; ++n) {
        if (ui_ok) {
            render();
            test_stall_once();
        }
        if (!display.swap() || !ui_ok) {
            sceKernelUsleep(16 * 1000);  // no vsync to wait on
        }
        if (n % 60 == 0) {
            watch_address();
            quit_if_asked();
        }
    }
#else
    // The quit request until the system closes the title: a title may not
    // return from main or exit.
    for (;;) {
        sceKernelUsleep(500 * 1000);
        watch_address();
        quit_if_asked();
        test_stall_once();
    }
#endif
}
