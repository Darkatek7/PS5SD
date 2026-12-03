// Storage on the console: how much room /data and the USB drives have, what
// the app's folders use, and whether a download fits.
//
// Header only (build-app.sh compiles each .cpp by name; main.cpp, models.cpp
// and downloader.cpp include this), and the PS5 SDK has what it uses: stat.
// Not statfs: the title loads no module that defines it (build-app.sh warns),
// so it would be null at run time.
//
// GET /ps5sd/v1/app/storage:
//   {"console": {"path": "/data", "free": n},
//    "used": {"models": n, "loras": n, "gallery": n, "upscalers": n},
//    "usb": [{"id": "usb0", "path": "/mnt/usb0", "free": n}]}
// free is null when it is not known. The title cannot read it itself (its
// statvfs answers 64 GiB with 16 GiB free for every path), so main.cpp asks
// ftpsrv (ftp_free_space: AVBL). There is no total for the same reason.
//
// The models and the LoRAs can lie on another drive (the extended storage
// /mnt/ext0 and /mnt/ext1, or a USB drive). /data/PS5SD/storage.txt names it
// (read_models_drive), and the same answer has
//    "models_on": {"drive": "ext1", "path": "/mnt/ext1/PS5SD", "there": true},
//    "loras_on": {"drive": "usb1", "path": "/mnt/usb1/PS5SD", "there": true},
//    "drives": [{"id": "console", "kind": "console", "path": "/data", "free": n,
//                "has": ["models", "loras", "presets"]}, ...]
// kind is "console", "extended" or "usb". there is false when that drive is
// not mounted. The LoRAs can be on another drive than the models: storage.txt's
// second line names it (read_storage_drives). model_move.hpp moves the files,
// copies them to a drive (a backup) and loads such a copy back. has names the
// kinds whose folder PS5SD/<kind> on that drive holds a file (folder_has_files):
// the live folders, or a copy. used has "presets" too.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <sys/stat.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include "json.hpp"

namespace ps5sd {

// A download that is not to fill the console: it needs its size plus this much free.
constexpr uint64_t kSpaceMargin = 1024ull * 1024 * 1024;

// "7.3 GB": decimal gigabytes with one digit.
inline std::string gigabytes_text(uint64_t bytes) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / 1e9);
    return text;
}

// "" when needed bytes (and the margin) fit in free_bytes, else the error a
// download fails with. needed 0 (size not known) always fits. path is where
// it goes: a file under /mnt/<drive>/ names that drive.
inline std::string space_shortfall(uint64_t needed, uint64_t free_bytes, const std::string & path = "") {
    if (needed == 0 || needed + kSpaceMargin <= free_bytes) {
        return {};
    }
    std::string where = "the console";
    if (path.compare(0, 5, "/mnt/") == 0 && path.size() > 5) {
        where = path.substr(5, path.find('/', 5) == std::string::npos ? std::string::npos : path.find('/', 5) - 5);
    }
    return "Not enough space on " + where + ": it needs " + gigabytes_text(needed) + ", " + gigabytes_text(free_bytes) +
           " are free.";
}

// A drive id: usb0 to usb7, as /mnt has them.
inline bool usb_id_ok(const std::string & id) {
    return id.size() == 4 && id.compare(0, 3, "usb") == 0 && id[3] >= '0' && id[3] <= '7';
}

// Is dir a mounted file system rather than an empty mount point? True when
// dir lies on another device than its parent.
inline bool is_mount_point(uint64_t dev, uint64_t parent_dev) {
    return dev != parent_dev;
}

// Is dir a folder that lies on another device than parent? (A mounted file
// system, not an empty mount point.)
inline bool dir_is_mounted(const std::string & dir, const std::string & parent_dir) {
    struct stat st, parent;
    if (stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || stat(parent_dir.c_str(), &parent) != 0) {
        return false;
    }
    return is_mount_point(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(parent.st_dev));
}

// Is a drive mounted at <root>/<id>? On the PS5 /mnt/usb0 to usb7 always
// exist as folders; an empty one lies on the same device as /mnt.
inline bool usb_mounted(const std::string & root, const std::string & id) {
    return usb_id_ok(id) && dir_is_mounted(root + "/" + id, root);
}

struct UsbDrive {
    std::string id, path;
    int64_t     free_bytes = -1;  // -1: not known
};

// The drives that are mounted under root, in id order, without their free space.
inline std::vector<UsbDrive> usb_drives(const std::string & root) {
    std::vector<UsbDrive> out;
    for (char c = '0'; c <= '7'; c++) {
        UsbDrive d;
        d.id   = std::string("usb") + c;
        d.path = root + "/" + d.id;
        if (usb_mounted(root, d.id)) {
            out.push_back(d);
        }
    }
    return out;
}

// A drive that can hold the models and the LoRAs: "console" (/data), the
// extended storage "ext0" and "ext1" (the M.2 slot), or a USB drive "usb0" to "usb7".
inline bool storage_drive_ok(const std::string & id) {
    return id == "console" || id == "ext0" || id == "ext1" || usb_id_ok(id);
}

// The app's folder on a drive: /data/PS5SD on the console, <mnt>/ext1/PS5SD on
// the others. "" for an id that is not a drive.
inline std::string drive_root(const std::string & id, const std::string & mnt = "/mnt",
                              const std::string & console = "/data") {
    if (id == "console") {
        return console + "/PS5SD";
    }
    return storage_drive_ok(id) ? mnt + "/" + id + "/PS5SD" : std::string();
}

// Is the drive there? The console always. The others when a file system is
// mounted at <mnt>/<id>: /mnt/ext0 and an unplugged /mnt/usbN are empty mount
// points that must never be written to.
inline bool drive_there(const std::string & mnt, const std::string & id) {
    if (id == "console") {
        return true;
    }
    return storage_drive_ok(id) && dir_is_mounted(mnt + "/" + id, mnt);
}

struct StorageDrive {
    std::string id;
    std::string kind;  // "console", "extended" or "usb"
    std::string path;
    int64_t     free_bytes = -1;  // -1: not known
    std::vector<std::string> has;  // the kinds with a file in PS5SD/<kind> on it: "models", "loras", "presets"
};

// The drives that can be chosen: the console first (its path is console), then
// ext0, ext1 and usb0 to usb7 as far as they are mounted. Without free space.
inline std::vector<StorageDrive> storage_drives(const std::string & mnt, const std::string & console = "/data") {
    std::vector<StorageDrive> out;
    out.push_back({ "console", "console", console, -1, {} });
    for (const char * id : { "ext0", "ext1" }) {
        if (drive_there(mnt, id)) {
            out.push_back({ id, "extended", mnt + "/" + id, -1, {} });
        }
    }
    for (const UsbDrive & u : usb_drives(mnt)) {
        out.push_back({ u.id, "usb", u.path, -1, {} });
    }
    return out;
}

// The file with the drive that holds the models and the LoRAs: one line, the
// id. "console" when the file is not there, empty, or holds no drive id.
inline std::string read_models_drive(const std::string & file) {
    std::ifstream in(file, std::ios::binary);
    std::string   line;
    if (!in || !std::getline(in, line)) {
        return "console";
    }
    const size_t a = line.find_first_not_of(" \t\r\n");
    const size_t b = line.find_last_not_of(" \t\r\n");
    line           = a == std::string::npos ? std::string() : line.substr(a, b - a + 1);
    return storage_drive_ok(line) ? line : "console";
}

// Writes the id whole or not at all (a temporary file, then a rename). False
// for an id that is not a drive (the file stays as it is) or a write that fails.
inline bool write_models_drive(const std::string & file, const std::string & id) {
    if (!storage_drive_ok(id)) {
        return false;
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path  parent = fs::path(file).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
    }
    const std::string tmp = file + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << id << "\n";
        out.flush();
        if (!out) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// Where the models and the LoRAs are, each a drive id.
struct StorageDrives {
    std::string models = "console", loras = "console";
};

// storage.txt: the first line is the models' drive, the second the LoRAs'. A
// file with one line (as 1.9.0 to 1.11.0 wrote it) puts both on that drive,
// and so does a second line that holds no drive id.
inline StorageDrives read_storage_drives(const std::string & file) {
    StorageDrives out;
    out.models = read_models_drive(file);
    out.loras  = out.models;
    std::ifstream in(file, std::ios::binary);
    std::string   line;
    if (in && std::getline(in, line) && std::getline(in, line)) {
        const size_t a = line.find_first_not_of(" \t\r\n");
        const size_t b = line.find_last_not_of(" \t\r\n");
        line           = a == std::string::npos ? std::string() : line.substr(a, b - a + 1);
        if (storage_drive_ok(line)) {
            out.loras = line;
        }
    }
    return out;
}

// Writes both whole or not at all, as write_models_drive: one line while both
// are on the same drive (an older build reads that as it always did), two when
// they differ (an older build then looks for the LoRAs on the models' drive).
// False for an id that is not a drive, or a write that fails.
inline bool write_storage_drives(const std::string & file, const StorageDrives & drives) {
    if (!storage_drive_ok(drives.models) || !storage_drive_ok(drives.loras)) {
        return false;
    }
    if (drives.models == drives.loras) {
        return write_models_drive(file, drives.models);
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path  parent = fs::path(file).parent_path();
    if (!parent.empty()) {
        fs::create_directories(parent, ec);
    }
    const std::string tmp = file + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << drives.models << "\n" << drives.loras << "\n";
        out.flush();
        if (!out) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, file, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

// The bytes of the regular files under dir (all folders below it, hidden ones
// too: the gallery's thumbnails count). 0 for a folder that is not there.
inline uint64_t dir_bytes(const std::string & dir) {
    namespace fs = std::filesystem;
    uint64_t      sum = 0;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end) {
        std::error_code e2;
        if (it->is_regular_file(e2) && !e2) {
            const uint64_t n = it->file_size(e2);
            if (!e2) {
                sum += n;
            }
        }
        it.increment(ec);
    }
    return sum;
}

// Is there a regular file under dir (in it or a folder below it)? A ".part"
// (a download or a copy that did not end) does not count, nor do empty folders.
// Stops at the first one, so a full folder costs little.
inline bool folder_has_files(const std::string & dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    while (!ec && it != end) {
        std::error_code   e2;
        const std::string name = it->path().filename().string();
        if (it->is_regular_file(e2) && !e2 &&
            !(name.size() > 5 && name.compare(name.size() - 5, 5, ".part") == 0)) {
            return true;
        }
        it.increment(ec);
    }
    return false;
}

// The kinds that have a file in <root>/<kind>: "models", "loras", "presets".
inline std::vector<std::string> kinds_with_files(const std::string & root) {
    std::vector<std::string> out;
    if (root.empty()) {
        return out;
    }
    for (const char * kind : { "models", "loras", "presets" }) {
        if (folder_has_files(root + "/" + kind)) {
            out.push_back(kind);
        }
    }
    return out;
}

// Remembers a value for a while (the folder sizes: walking the gallery takes
// time). now is a parameter so a test can move the clock.
class SizeCache {
  public:
    explicit SizeCache(int seconds = 30) : seconds_(seconds) {}

    template <class F> uint64_t get(const std::string & key, std::chrono::steady_clock::time_point now, F && compute) {
        {
            std::lock_guard<std::mutex> lock(m_);
            const auto                  it = map_.find(key);
            if (it != map_.end() && now - it->second.at < std::chrono::seconds(seconds_)) {
                return it->second.value;
            }
        }
        const uint64_t value = compute();  // outside the lock: it walks a folder
        std::lock_guard<std::mutex> lock(m_);
        map_[key] = { value, now };
        return value;
    }

  private:
    struct Entry {
        uint64_t                              value;
        std::chrono::steady_clock::time_point at;
    };
    int                          seconds_;
    std::mutex                   m_;
    std::map<std::string, Entry> map_;
};

struct StorageInfo {
    std::string console_path = "/data";
    int64_t     console_free = -1;  // -1: not known
    uint64_t    models = 0, loras = 0, gallery = 0, upscalers = 0, presets = 0;
    std::vector<UsbDrive> usb;
    // Where the models and the LoRAs are (storage.txt) and the drives to choose from.
    std::vector<StorageDrive> drives;
    std::string               models_drive = "console", models_path = "/data/PS5SD";
    bool                      models_there = true;  // the drive is mounted
    std::string               loras_drive = "console", loras_path = "/data/PS5SD";
    bool                      loras_there = true;
};

inline std::string storage_json(const StorageInfo & s) {
    auto           free_of = [](int64_t n) { return n < 0 ? nlohmann::json(nullptr) : nlohmann::json(n); };
    nlohmann::json usb     = nlohmann::json::array();
    for (const UsbDrive & d : s.usb) {
        usb.push_back({ { "id", d.id }, { "path", d.path }, { "free", free_of(d.free_bytes) } });
    }
    nlohmann::json drives = nlohmann::json::array();
    for (const StorageDrive & d : s.drives) {
        drives.push_back({ { "id", d.id },
                           { "kind", d.kind },
                           { "path", d.path },
                           { "free", free_of(d.free_bytes) },
                           { "has", d.has } });
    }
    const nlohmann::json out = {
        { "console", { { "path", s.console_path }, { "free", free_of(s.console_free) } } },
        { "used",
          { { "models", s.models },
            { "loras", s.loras },
            { "gallery", s.gallery },
            { "upscalers", s.upscalers },
            { "presets", s.presets } } },
        { "usb", usb },
        { "models_on", { { "drive", s.models_drive }, { "path", s.models_path }, { "there", s.models_there } } },
        { "loras_on", { { "drive", s.loras_drive }, { "path", s.loras_path }, { "there", s.loras_there } } },
        { "drives", drives }
    };
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace ps5sd
