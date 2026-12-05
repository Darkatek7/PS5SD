// Moves the models and the LoRAs to another drive: the extended storage
// (/mnt/ext0, /mnt/ext1, the M.2 slot) or a USB drive, and back. Both, or only
// one of the two (plan_move): each has its own drive (storage.hpp).
//
// The files are copied first, each one through <name>.part and a rename, and
// checked by their size. Only when all of them are there does the move commit
// (the caller writes storage.txt and switches the app's folders), and only
// then are the sources deleted. A move that fails or is stopped before the
// commit leaves the sources as they were. The copies that are complete stay on
// the destination, so the next run skips them and goes on from there. A move
// skips a file only when the one there has the same bytes: it reads both first,
// since the source is deleted afterwards. A file of the same name and size with
// other bytes (an old copy of a file that changed) is copied over.
//
// While files move, no model is loaded: the worker asks the caller to unload
// it first (enter_standby) and to load it again at the end (leave_standby,
// on every path). The memory is the one pool of the console (docs/CONSOLE.md).
//
// The bytes go through a MoveSink. The title's own is FtpMoveSink (ftpsrv on
// loopback, as the downloader writes, because the title's own writes to /data
// slow down after 1.4 GB, docs/CONSOLE.md), with LocalMoveSink as the way out
// when no ftpsrv answers, and what the tests use. Both read the source with
// pread in 8 MiB blocks: std::ifstream splits large reads and reads about
// 100 MB/s on the console, pread 1.6 GB/s.
//
// The same worker makes a copy (GitHub issue 30: a backup in case the console
// is wiped) and loads such a copy back (plan_copy, plan_restore; MoveRoots.mode).
// A copy goes into the folders a move would use (<drive>/PS5SD/models, /loras,
// /presets) and leaves the sources as they are: no standby, no commit, nothing
// deleted. A load back copies <drive>/PS5SD/<kind> into the folder where that
// kind is now and never overwrites a file that is there. Neither takes a ".part"
// (a download or a copy that did not end).
//
// One worker thread does it all, so no HTTP thread waits for a drive.
//
// Header only (build-app.sh compiles each .cpp by name). Needs ftp_writer.cpp
// linked, as the app and the tests have it.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "ftp_writer.hpp"
#include "json.hpp"
#include "storage.hpp"
#include "thread_guard.hpp"

namespace ps5sd {

// The drive's side of a move.
class MoveSink {
  public:
    virtual ~MoveSink() = default;
    // The folder exists afterwards (made with its parents if need be).
    virtual bool ensure_dir(const std::string & dir, std::string & error) = 0;
    // The size of a file that is there; false if it is not.
    virtual bool size(const std::string & path, uint64_t & out) = 0;
    // src to dst, through dst + ".part", then a rename. progress(n) after each
    // block that is written. When stop is set: false, error "stopped". Any
    // failure removes the .part (as far as it can).
    virtual bool put(const std::string & src, const std::string & dst, const std::atomic<bool> & stop,
                     const std::function<void(uint64_t)> & progress, std::string & error) = 0;
    // Deletes a file. A file that is not there is no failure.
    virtual bool remove(const std::string & path, std::string & error) = 0;
};

constexpr size_t kMoveBlock = 8u * 1024 * 1024;
// A file on the destination with the source's size may be skipped (an earlier
// move that stopped, or a copy) only from this size on. A smaller one (an info
// file, a preview) is copied again: it may have been changed in between, to the
// same length. A copy skips such a file; a move compares its bytes first.
constexpr uint64_t kMoveSkipMin = 16ull * 1024 * 1024;

inline std::string mm_errno_text() {
    return std::strerror(errno);
}

inline bool mm_local_ensure_dir(const std::string & dir, std::string & error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::is_directory(dir, ec)) {
        return true;
    }
    fs::create_directories(dir, ec);
    if (!fs::is_directory(dir, ec)) {
        error = "cannot make " + dir;
        return false;
    }
    return true;
}

inline bool mm_local_size(const std::string & path, uint64_t & out) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec) || ec) {
        return false;
    }
    const auto n = fs::file_size(path, ec);
    if (ec) {
        return false;
    }
    out = n;
    return true;
}

// Reads src with pread in kMoveBlock blocks and hands each to emit(data, n,
// error), which says whether it took it. False with error: "stopped" when stop
// is set (checked before each block), "cannot read ..." or what emit said.
template <class Emit>
inline bool mm_read_blocks(const std::string & src, const std::atomic<bool> & stop, Emit && emit, std::string & error) {
    const int fd = ::open(src.c_str(), O_RDONLY);
    if (fd < 0) {
        error = "cannot read " + src + ": " + mm_errno_text();
        return false;
    }
    std::vector<char> buffer(kMoveBlock);
    off_t             offset = 0;
    bool              ok     = true;
    for (;;) {
        if (stop) {
            error = "stopped";
            ok    = false;
            break;
        }
        const ssize_t n = ::pread(fd, buffer.data(), buffer.size(), offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0) {
            error = "cannot read " + src + ": " + mm_errno_text();
            ok    = false;
            break;
        }
        if (n == 0) {
            break;
        }
        if (!emit(buffer.data(), static_cast<size_t>(n), error)) {
            ok = false;
            break;
        }
        offset += n;
    }
    ::close(fd);
    return ok;
}

// Up to n bytes of fd from offset, fewer only at the end of the file; -1 when it cannot be read.
inline ssize_t mm_pread_full(int fd, char * data, size_t n, off_t offset) {
    size_t done = 0;
    while (done < n) {
        const ssize_t r = ::pread(fd, data + done, n - done, offset + static_cast<off_t>(done));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            break;
        }
        done += static_cast<size_t>(r);
    }
    return static_cast<ssize_t>(done);
}

enum class MmCompare { Same, Different, Stopped };

// Whether files a and b hold the same bytes, read with pread in kMoveBlock
// blocks of each. progress(n) after each block that is read, also the one that
// differs. Different also when one of them cannot be read: the caller copies
// then, and that copy says what is wrong. Stopped when stop is set (checked
// before each block).
inline MmCompare mm_compare_files(const std::string & a, const std::string & b, const std::atomic<bool> & stop,
                                  const std::function<void(uint64_t)> & progress) {
    const int fa = ::open(a.c_str(), O_RDONLY);
    if (fa < 0) {
        return MmCompare::Different;
    }
    const int fb = ::open(b.c_str(), O_RDONLY);
    if (fb < 0) {
        ::close(fa);
        return MmCompare::Different;
    }
    std::vector<char> ba(kMoveBlock), bb(kMoveBlock);
    off_t             offset = 0;
    MmCompare         result = MmCompare::Different;
    for (;;) {
        if (stop) {
            result = MmCompare::Stopped;
            break;
        }
        const ssize_t na = mm_pread_full(fa, ba.data(), ba.size(), offset);
        const ssize_t nb = na < 0 ? -1 : mm_pread_full(fb, bb.data(), bb.size(), offset);
        if (na < 0 || nb < 0) {
            break;
        }
        if (progress && na > 0) {
            progress(static_cast<uint64_t>(na));
        }
        if (na != nb || std::memcmp(ba.data(), bb.data(), static_cast<size_t>(na)) != 0) {
            break;
        }
        if (na == 0) {
            result = MmCompare::Same;
            break;
        }
        offset += na;
    }
    ::close(fa);
    ::close(fb);
    return result;
}

// Plain writes by the title itself (and what the tests use).
class LocalMoveSink : public MoveSink {
  public:
    bool ensure_dir(const std::string & dir, std::string & error) override { return mm_local_ensure_dir(dir, error); }
    bool size(const std::string & path, uint64_t & out) override { return mm_local_size(path, out); }
    bool put(const std::string & src, const std::string & dst, const std::atomic<bool> & stop,
             const std::function<void(uint64_t)> & progress, std::string & error) override {
        const std::string part = dst + ".part";
        int               out  = ::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) {
            error = "cannot write " + part + ": " + mm_errno_text();
            return false;
        }
        bool ok = mm_read_blocks(
            src, stop,
            [&](const char * data, size_t n, std::string & e) {
                size_t done = 0;
                while (done < n) {
                    const ssize_t w = ::write(out, data + done, n - done);
                    if (w < 0 && errno == EINTR) {
                        continue;
                    }
                    if (w <= 0) {
                        e = "cannot write " + part + ": " + (w < 0 ? mm_errno_text() : std::string("no space"));
                        return false;
                    }
                    done += static_cast<size_t>(w);
                }
                if (progress) {
                    progress(n);
                }
                return true;
            },
            error);
        if (::close(out) != 0 && ok) {
            error = "cannot write " + part + ": " + mm_errno_text();
            ok    = false;
        }
        std::error_code ec;
        if (ok) {
            std::filesystem::rename(part, dst, ec);
            if (ec) {
                error = "cannot rename " + part + ": " + ec.message();
                ok    = false;
            }
        }
        if (!ok) {
            std::filesystem::remove(part, ec);
        }
        return ok;
    }
    bool remove(const std::string & path, std::string & error) override {
        std::error_code ec;
        std::filesystem::remove(path, ec);  // false without an error: it was not there
        if (ec) {
            error = "cannot delete " + path + ": " + ec.message();
            return false;
        }
        return true;
    }
};

// Through ftpsrv (connect_ftp_writer: the user's on 2121, else PS5SD's own on 2122).
class FtpMoveSink : public MoveSink {
  public:
    // False with error when no ftpsrv answers.
    bool open(std::string & error) { return connect_ftp_writer(ftp_, error); }

    bool ensure_dir(const std::string & dir, std::string & error) override {
        if (mm_local_ensure_dir(dir, error)) {
            return true;
        }
        // the folder and its parents, one MKD each (an existing one answers with an error)
        size_t from = 1;
        while (from <= dir.size()) {
            const size_t      slash = dir.find('/', from);
            const std::string path  = dir.substr(0, slash);
            std::error_code   ec;
            if (!std::filesystem::is_directory(path, ec)) {
                std::string e;
                ftp_.mkdir(path, e);
            }
            if (slash == std::string::npos) {
                break;
            }
            from = slash + 1;
        }
        error.clear();
        std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) {
            error = "cannot make " + dir;
            return false;
        }
        return true;
    }
    bool size(const std::string & path, uint64_t & out) override {
        if (mm_local_size(path, out)) {
            return true;
        }
        std::string e;
        return ftp_.size(path, out, e);
    }
    bool put(const std::string & src, const std::string & dst, const std::atomic<bool> & stop,
             const std::function<void(uint64_t)> & progress, std::string & error) override {
        const std::string part = dst + ".part";
        if (!ftp_.begin(part, 0, error)) {
            return false;
        }
        const bool streamed = mm_read_blocks(
            src, stop,
            [&](const char * data, size_t n, std::string & e) {
                if (!ftp_.send(data, n, e)) {
                    return false;
                }
                if (progress) {
                    progress(n);
                }
                return true;
            },
            error);
        if (!streamed) {
            std::string ignored;
            ftp_.end(ignored);  // closes the transfer (a send that failed has closed it already)
            remove_part(part);
            return false;
        }
        if (!ftp_.end(error)) {
            remove_part(part);
            return false;
        }
        std::string     rename_error;
        std::error_code ec;
        if (!ftp_.rename(part, dst, rename_error)) {
            std::filesystem::rename(part, dst, ec);
            if (ec) {
                // a file of another size may be in the way: take it away and ask again
                std::string ignored;
                remove(dst, ignored);
                if (!ftp_.rename(part, dst, rename_error)) {
                    error = "cannot rename " + part + ": " + rename_error;
                    remove_part(part);
                    return false;
                }
            }
        }
        return true;
    }
    bool remove(const std::string & path, std::string & error) override {
        std::error_code ec;
        std::filesystem::remove(path, ec);  // false without an error: it was not there
        if (!ec) {
            return true;
        }
        std::string e;
        if (ftp_.remove(path, e)) {
            return true;
        }
        error = "cannot delete " + path + ": " + (e.empty() ? ec.message() : e);
        return false;
    }

  private:
    // The own file system first (the connection may be gone), then DELE.
    void remove_part(const std::string & part) {
        std::string ignored;
        remove(part, ignored);
    }

    FtpWriter ftp_;
};

struct MoveState {
    std::string state = "idle";  // idle, preparing, copying, deleting (a move only), done, failed, cancelled
    std::string mode  = "move";  // move, copy (a backup on another drive) or restore (a copy loaded back)
    std::string from, to;        // drive ids; from is where the first kind of what was (restore: the drive
                                 // loaded from), to where it goes (restore: where the first kind goes)
    std::vector<std::string> what;  // the kinds: "models", "loras", "presets" (not in a move)
    std::string file;            // the one being copied, from its root: "models/diffusion_models/x.gguf"
    std::string error, warning;
    uint64_t    files_total = 0, files_done = 0, skipped = 0;
    uint64_t    bytes_total = 0, bytes_done = 0;  // the bytes to copy, without the skipped files. A move counts
                                                  // the ones it compares too: a file that differs counts with
                                                  // what was read of it, then with its copy
    double      seconds = 0;                      // since the start, frozen at the end
};

// GET models/move (the caller's route).
inline std::string move_state_json(const MoveState & s) {
    const nlohmann::json j = { { "state", s.state },
                               { "mode", s.mode },
                               { "from", s.from },
                               { "to", s.to },
                               { "what", s.what },
                               { "file", s.file },
                               { "error", s.error },
                               { "warning", s.warning },
                               { "files_total", s.files_total },
                               { "files_done", s.files_done },
                               { "skipped", s.skipped },
                               { "bytes_total", s.bytes_total },
                               { "bytes_done", s.bytes_done },
                               { "seconds", s.seconds } };
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

struct MoveHooks {
    // Unloads the model and returns when it is gone. False with error when it cannot.
    std::function<bool(std::string & error)> enter_standby;
    // Loads the active model again. Called once on every path once enter_standby was called.
    std::function<void()> leave_standby;
    // All files are on the destination: write storage.txt and switch the app's folders,
    // for the kinds that moved (what: "models", "loras").
    std::function<bool(const std::string & to, const std::vector<std::string> & what, std::string & error)> commit;
    // The bytes free on the drive that holds path (AVBL). False: not known.
    std::function<bool(const std::string & path, uint64_t & free_bytes, std::string & error)> free_space;
    std::function<std::unique_ptr<MoveSink>(std::string & error)> make_sink;
    // Optional: each change of phase, and while copying at most once a second.
    std::function<void(const MoveState &)> on_state;
};

// from[i] goes to to[i], and what[i] names its kind ("models", "loras",
// "presets"). to_drive_path is what free_space is asked about ("/data",
// "/mnt/ext1"); to_ids and to_paths, when set, name the drive of each to[i] and
// its path (a load back may go to two drives). mode: "move" (the commit switches
// the folders, then the sources go), "copy" (a backup: the sources stay, no
// commit) or "restore" (a copy loaded back: the sources stay, a file that is
// there is never overwritten, no commit).
struct MoveRoots {
    std::vector<std::string> from, to, what;
    std::string              to_drive_path;
    std::vector<std::string> to_ids, to_paths;
    std::string              mode = "move";
};

inline bool move_mode_ok(const std::string & mode) {
    return mode == "move" || mode == "copy" || mode == "restore";
}

// What a request for a move comes to.
struct MovePlan {
    std::vector<std::string> what;  // the kinds that move, models first
    std::string              from;  // the drive of the first of them
    StorageDrives            after; // where both kinds are once it is committed
    MoveRoots                roots;
};

// "the models", "the LoRAs", "the models and LoRAs", "the LoRAs and presets",
// "the models, LoRAs and presets" (an empty list: the models and LoRAs).
inline std::string move_what_text(const std::vector<std::string> & what) {
    auto       has     = [&](const char * kind) { return std::find(what.begin(), what.end(), kind) != what.end(); };
    const bool presets = has("presets");
    const bool models = what.empty() || has("models"), loras = what.empty() || has("loras");
    std::vector<std::string> names;
    if (models || (!loras && !presets)) {
        names.push_back("models");
    }
    if (loras) {
        names.push_back("LoRAs");
    }
    if (presets) {
        names.push_back("presets");
    }
    std::string out = "the " + names[0];
    for (size_t i = 1; i < names.size(); i++) {
        out += (i + 1 == names.size() ? " and " : ", ") + names[i];
    }
    return out;
}

// The kinds of asked, in the order models, loras, presets, each once; an empty
// asked: all of them. presets only where with_presets. False with error for one
// that is none.
inline bool mm_kinds(const std::vector<std::string> & asked, bool with_presets, std::vector<std::string> & out,
                     std::string & error) {
    out.clear();
    const std::vector<std::string> all = with_presets ? std::vector<std::string>{ "models", "loras", "presets" }
                                                      : std::vector<std::string>{ "models", "loras" };
    for (const std::string & kind : asked) {
        if (std::find(all.begin(), all.end(), kind) == all.end()) {
            error = "what names \"" + kind + "\"; it is a list of " +
                    (with_presets ? "\"models\", \"loras\" and \"presets\"" : "\"models\" and \"loras\"");
            return false;
        }
    }
    for (const std::string & kind : all) {
        if (asked.empty() || std::find(asked.begin(), asked.end(), kind) != asked.end()) {
            out.push_back(kind);
        }
    }
    return true;
}

// The drive a kind is on: storage.txt's for the models and the LoRAs, the console for the presets.
inline std::string mm_kind_drive(const StorageDrives & now, const std::string & kind) {
    return kind == "models" ? now.models : kind == "loras" ? now.loras : std::string("console");
}

// What free_space is asked about for a drive: "/data", "/mnt/ext1".
inline std::string mm_drive_path(const std::string & id, const std::string & mnt, const std::string & console) {
    return id == "console" ? console : mnt + "/" + id;
}

// The move of the kinds in asked (empty: both) from where they are (now) to
// the drive to. A kind that is on to already is left out. False with error
// for a kind that is none, a drive that is none, and when nothing is left to
// move. mnt and console are where the drives are (the tests pass their own).
inline bool plan_move(const std::string & to, const std::vector<std::string> & asked, const StorageDrives & now,
                      MovePlan & plan, std::string & error, const std::string & mnt = "/mnt",
                      const std::string & console = "/data") {
    plan = MovePlan{};
    if (!storage_drive_ok(to)) {
        error = "no such drive: " + to + "; it is console, ext0, ext1 or usb0 to usb7";
        return false;
    }
    std::vector<std::string> wanted;
    if (!mm_kinds(asked, false, wanted, error)) {
        return false;
    }
    const std::string to_path = mm_drive_path(to, mnt, console);
    plan.after                = now;
    for (const std::string & kind : wanted) {
        const std::string & from = kind == "models" ? now.models : now.loras;
        if (from == to) {
            continue;
        }
        if (plan.what.empty()) {
            plan.from = from;
        }
        plan.what.push_back(kind);
        plan.roots.what.push_back(kind);
        plan.roots.from.push_back(drive_root(from, mnt, console) + "/" + kind);
        plan.roots.to.push_back(drive_root(to, mnt, console) + "/" + kind);
        plan.roots.to_ids.push_back(to);
        plan.roots.to_paths.push_back(to_path);
        (kind == "models" ? plan.after.models : plan.after.loras) = to;
    }
    if (plan.what.empty()) {
        error = move_what_text(wanted) + " are on " + to + " already";
        return false;
    }
    plan.roots.to_drive_path = to_path;
    return true;
}

// A copy (a backup) of the kinds in asked (empty: the models, the LoRAs and the
// presets) from where they are (now; the presets are on the console) to the
// drive to, into the folders a move would use. A kind that is on to already is
// left out. False with error for a kind or a drive that is none, and when
// nothing is left. plan.after is now: a copy changes no folder.
inline bool plan_copy(const std::string & to, const std::vector<std::string> & asked, const StorageDrives & now,
                      MovePlan & plan, std::string & error, const std::string & mnt = "/mnt",
                      const std::string & console = "/data") {
    plan = MovePlan{};
    if (!storage_drive_ok(to)) {
        error = "no such drive: " + to + "; it is console, ext0, ext1 or usb0 to usb7";
        return false;
    }
    std::vector<std::string> wanted;
    if (!mm_kinds(asked, true, wanted, error)) {
        return false;
    }
    const std::string to_path = mm_drive_path(to, mnt, console);
    plan.after                = now;
    for (const std::string & kind : wanted) {
        const std::string from = mm_kind_drive(now, kind);
        if (from == to) {
            continue;
        }
        if (plan.what.empty()) {
            plan.from = from;
        }
        plan.what.push_back(kind);
        plan.roots.what.push_back(kind);
        plan.roots.from.push_back(drive_root(from, mnt, console) + "/" + kind);
        plan.roots.to.push_back(drive_root(to, mnt, console) + "/" + kind);
        plan.roots.to_ids.push_back(to);
        plan.roots.to_paths.push_back(to_path);
    }
    if (plan.what.empty()) {
        error = move_what_text(wanted) + " are on " + to + " already";
        return false;
    }
    plan.roots.to_drive_path = to_path;
    plan.roots.mode          = "copy";
    return true;
}

// A copy on the drive from loaded back: <from>/PS5SD/<kind> into the folder
// where that kind is now (now; the presets: the console). An empty asked: each
// kind whose folder on from holds a file (folder_has_files). A kind that is on
// from is left out: that folder is the live one, not a copy. False with error
// for a kind or a drive that is none, a kind asked for that has no file there,
// and when nothing is left. plan.from is from; plan.after is now.
inline bool plan_restore(const std::string & from, const std::vector<std::string> & asked, const StorageDrives & now,
                         MovePlan & plan, std::string & error, const std::string & mnt = "/mnt",
                         const std::string & console = "/data") {
    plan = MovePlan{};
    if (!storage_drive_ok(from)) {
        error = "no such drive: " + from + "; it is console, ext0, ext1 or usb0 to usb7";
        return false;
    }
    std::vector<std::string> wanted;
    if (!mm_kinds(asked, true, wanted, error)) {
        return false;
    }
    std::vector<std::string> live, none;
    plan.after = now;
    for (const std::string & kind : wanted) {
        const std::string to = mm_kind_drive(now, kind);
        if (to == from) {
            live.push_back(kind);
            continue;
        }
        const std::string src = drive_root(from, mnt, console) + "/" + kind;
        if (!folder_has_files(src)) {
            none.push_back(kind);
            continue;
        }
        plan.what.push_back(kind);
        plan.roots.what.push_back(kind);
        plan.roots.from.push_back(src);
        plan.roots.to.push_back(drive_root(to, mnt, console) + "/" + kind);
        plan.roots.to_ids.push_back(to);
        plan.roots.to_paths.push_back(mm_drive_path(to, mnt, console));
    }
    if (!asked.empty() && !none.empty()) {
        error = from + " has no copy of " + move_what_text(none);
        return false;
    }
    if (plan.what.empty()) {
        error = none.empty() ? move_what_text(live) + " are on " + from + " itself; there is no copy of them to load"
                             : from + " has no copy of " + move_what_text(none) + " to load";
        return false;
    }
    plan.from                = from;
    plan.roots.to_drive_path = plan.roots.to_paths[0];
    plan.roots.mode          = "restore";
    return true;
}

// The folder without its trailing slashes ("/" stays).
inline std::string mm_trim_slash(std::string path) {
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

// Are a and b the same folder, or one inside the other?
inline bool mm_overlap(const std::string & a_in, const std::string & b_in) {
    const std::string a = mm_trim_slash(a_in), b = mm_trim_slash(b_in);
    auto              inside = [](const std::string & outer, const std::string & inner) {
        return outer == "/" || (inner.size() > outer.size() && inner.compare(0, outer.size(), outer) == 0 &&
                                inner[outer.size()] == '/');
    };
    return a == b || inside(a, b) || inside(b, a);
}

class ModelMover {
  public:
    // skip_min: kMoveSkipMin; the tests pass 0.
    explicit ModelMover(MoveHooks hooks, uint64_t skip_min = kMoveSkipMin) : hooks_(std::move(hooks)), skip_min_(skip_min) {}
    // Asks a running move to stop and waits for it.
    ~ModelMover() {
        stop_ = true;
        join_thread();
    }
    ModelMover(const ModelMover &)             = delete;
    ModelMover & operator=(const ModelMover &) = delete;

    // Starts the move of roots.from to roots.to, which is on the drive to_id;
    // from_id is the drive of the first folder (plan_move). False with error
    // when one runs, when an id is not a drive or the two are the same, or when
    // the folders are not apart (a move onto itself would delete the only copy).
    bool start(const std::string & from_id, const std::string & to_id, const MoveRoots & roots, std::string & error) {
        if (!storage_drive_ok(from_id) || !storage_drive_ok(to_id)) {
            error = "That is not a drive.";
            return false;
        }
        if (from_id == to_id) {
            error = "The models are on that drive already.";
            return false;
        }
        if (!move_mode_ok(roots.mode)) {
            error = "There is no job \"" + roots.mode + "\"; it is move, copy or restore.";
            return false;
        }
        if (roots.from.empty() || roots.from.size() != roots.to.size() ||
            (!roots.what.empty() && roots.what.size() != roots.from.size()) ||
            (!roots.to_ids.empty() && roots.to_ids.size() != roots.to.size()) ||
            roots.to_paths.size() != roots.to_ids.size()) {
            error = "The move needs the same number of folders on both sides.";
            return false;
        }
        for (const std::string & a : roots.from) {
            for (const std::string & b : roots.to) {
                if (a.empty() || b.empty() || mm_overlap(a, b)) {
                    error = "The folders " + a + " and " + b + " are the same or lie in one another.";
                    return false;
                }
            }
        }
        if (!hooks_.make_sink) {
            error = "There is no way to write to the drive.";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            if (running_) {
                error = "A move runs already.";
                return false;
            }
            running_ = true;  // the place is ours from here
        }
        join_thread();  // the thread of the last move, which has finished
        stop_ = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            state_       = MoveState{};
            state_.state = "preparing";
            state_.mode  = roots.mode;
            state_.from  = from_id;
            state_.to    = to_id;
            state_.what  = roots.what;
            started_     = std::chrono::steady_clock::now();
            last_emit_   = started_;
        }
        try {
            thread_ = std::thread([this, from_id, to_id, roots] { run(from_id, to_id, roots); });
        } catch (const std::exception & e) {
            std::lock_guard<std::mutex> lock(m_);
            state_.state = "failed";
            state_.error = std::string("Cannot start the move: ") + e.what();
            running_     = false;
            error        = state_.error;
            return false;
        }
        emit();
        return true;
    }

    // Stops a copy. Ignored once the commit is passed (the files are deleted then).
    void cancel() {
        std::lock_guard<std::mutex> lock(m_);
        if (running_ && (state_.state == "preparing" || state_.state == "copying")) {
            stop_ = true;
        }
    }

    bool running() const {
        std::lock_guard<std::mutex> lock(m_);
        return running_;
    }

    // The mode of the job that runs ("move", "copy", "restore"), "" when none runs.
    std::string running_mode() const {
        std::lock_guard<std::mutex> lock(m_);
        return running_ ? state_.mode : std::string();
    }

    MoveState state() const {
        std::lock_guard<std::mutex> lock(m_);
        return snapshot_locked();
    }

  private:
    enum class Result { Done, Failed, Cancelled };

    struct Item {
        std::string label;  // "models/diffusion_models/x.gguf"
        std::string rel;    // "diffusion_models/x.gguf"
        std::string src, dst;
        size_t      root = 0;
        uint64_t    size = 0;
        bool        skip = false;
        bool        check = false;  // a move: there with the same size, so compared before it is skipped
    };

    MoveState snapshot_locked() const {
        MoveState s = state_;
        if (running_) {
            s.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
        }
        return s;
    }

    void join_thread() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    // The hooks run outside the lock: one may ask for state().
    void emit() {
        if (hooks_.on_state) {
            const MoveState s = state();
            run_guarded("model move: on_state", [&] { hooks_.on_state(s); });
        }
    }

    void set_phase(const char * phase) {
        {
            std::lock_guard<std::mutex> lock(m_);
            state_.state = phase;
        }
        emit();
    }

    void run(const std::string & from_id, const std::string & to_id, const MoveRoots & roots) {
        Result      result = Result::Failed;
        std::string error, thrown;
        bool        standby = false;
        if (!run_guarded("model move", [&] { result = work(to_id, roots, standby, error); }, &thrown)) {
            result = Result::Failed;
            error  = "The move stopped with an error: " + thrown;
        }
        if (standby && hooks_.leave_standby) {
            run_guarded("model move: leave standby", [&] { hooks_.leave_standby(); });
        }
        MoveState last;
        {
            std::lock_guard<std::mutex> lock(m_);
            state_.state   = result == Result::Done ? "done" : result == Result::Cancelled ? "cancelled" : "failed";
            state_.error   = result == Result::Failed ? error : std::string();
            state_.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
            running_       = false;
            last           = state_;
        }
        std::printf("ps5sd: model %s %s to %s: %s%s%s\n", roots.mode.c_str(), from_id.c_str(), to_id.c_str(),
                    last.state.c_str(), last.error.empty() ? "" : ": ", last.error.c_str());
        if (hooks_.on_state) {
            run_guarded("model move: on_state", [&] { hooks_.on_state(last); });
        }
    }

    // Every regular file under root, with its folder's names, in the order of
    // the relative path (without the ".part" ones when no_part). False with error
    // when a folder cannot be read; a root that is not there has no files.
    static bool list_root(const std::string & root_in, size_t index, std::string label, std::vector<Item> & out,
                          std::string & error, bool no_part = false) {
        namespace fs           = std::filesystem;
        const std::string root = mm_trim_slash(root_in);
        std::error_code   ec;
        if (!fs::is_directory(root, ec)) {
            return true;
        }
        std::vector<Item> found;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (!it->is_regular_file(e2) || e2) {
                continue;
            }
            Item item;
            item.root = index;
            item.src  = it->path().string();
            if (no_part && item.src.size() > 5 && item.src.compare(item.src.size() - 5, 5, ".part") == 0) {
                continue;
            }
            item.size = it->file_size(e2);
            if (e2) {
                error = "Cannot read " + item.src + ": " + e2.message();
                return false;
            }
            item.rel   = item.src.substr(root.size() + 1);
            item.label = label + "/" + item.rel;
            found.push_back(std::move(item));
        }
        if (ec) {
            error = "Cannot list " + root + ": " + ec.message();
            return false;
        }
        std::sort(found.begin(), found.end(), [](const Item & a, const Item & b) { return a.rel < b.rel; });
        for (Item & item : found) {
            out.push_back(std::move(item));
        }
        return true;
    }

    static std::string label_of(const std::string & root, size_t index) {
        const std::string trimmed = mm_trim_slash(root);
        const size_t      slash   = trimmed.rfind('/');
        const std::string name    = slash == std::string::npos ? trimmed : trimmed.substr(slash + 1);
        return name.empty() ? "folder" + std::to_string(index) : name;
    }

    Result work(const std::string & to_id, const MoveRoots & roots, bool & standby,
                std::string & error) {
        // a copy and a load back read the sources and leave them: the model may stay
        const bool move = roots.mode == "move", restore = roots.mode == "restore";
        emit();
        if (move && hooks_.enter_standby) {
            standby = true;
            std::string e;
            if (!hooks_.enter_standby(e)) {
                error = e.empty() ? "The model could not be unloaded." : e;
                return Result::Failed;
            }
        }
        if (stop_) {
            return Result::Cancelled;
        }
        std::string e;
        auto        sink = hooks_.make_sink(e);
        if (!sink) {
            error = e.empty() ? "There is no way to write to the drive." : e;
            return Result::Failed;
        }

        // the files, and which of them are on the destination already
        std::vector<Item> items;
        for (size_t i = 0; i < roots.from.size(); i++) {
            if (!list_root(roots.from[i], i, label_of(roots.from[i], i), items, error, !move)) {
                return Result::Failed;
            }
        }
        uint64_t skipped = 0, bytes_total = 0;
        for (Item & item : items) {
            item.dst = mm_trim_slash(roots.to[item.root]) + "/" + item.rel;
            uint64_t   have  = 0;
            const bool there     = sink->size(item.dst, have);
            const bool same_size = item.size >= skip_min_ && there && have == item.size;
            // a load back never overwrites; a copy skips a large file of the same size. A move deletes the
            // source afterwards, so it compares such a file first (in the copy loop) and copies it over if
            // its bytes differ: the same size alone is no proof (an old copy of a file that changed).
            item.skip  = restore ? there : !move && same_size;
            item.check = move && same_size;
            if (item.skip) {
                skipped++;
            } else {
                bytes_total += item.size;
            }
            if (stop_) {
                return Result::Cancelled;
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            state_.files_total = items.size();
            state_.skipped     = skipped;
            state_.bytes_total = bytes_total;
        }
        emit();

        // the room on each destination drive (nothing to copy needs none)
        const bool                             per_root = roots.to_paths.size() == roots.to.size();
        std::vector<std::string>               drive_ids, drive_paths;
        std::vector<uint64_t>                  drive_need;
        for (const Item & item : items) {
            // a file that is compared needs no room when it is the same; one that differs is replaced,
            // so it needs its size only for a while (and a drive that is full then fails that copy)
            if (item.skip || item.check) {
                continue;
            }
            const std::string & path = per_root ? roots.to_paths[item.root] : roots.to_drive_path;
            const std::string & id   = per_root ? roots.to_ids[item.root] : to_id;
            size_t              at   = 0;
            while (at < drive_paths.size() && drive_paths[at] != path) {
                at++;
            }
            if (at == drive_paths.size()) {
                drive_paths.push_back(path);
                drive_ids.push_back(id);
                drive_need.push_back(0);
            }
            drive_need[at] += item.size;
        }
        for (size_t i = 0; i < drive_paths.size() && hooks_.free_space; i++) {
            uint64_t free_bytes = 0;
            if (hooks_.free_space(drive_paths[i], free_bytes, e) && drive_need[i] + kSpaceMargin > free_bytes) {
                error = "Not enough space on " + drive_ids[i] + ": the " +
                        (move ? "move" : restore ? "load" : "copy") + " needs " + gigabytes_text(drive_need[i]) + ", " +
                        gigabytes_text(free_bytes) + " are free.";
                return Result::Failed;
            }
        }

        set_phase("copying");
        for (const std::string & to_root : roots.to) {
            if (!sink->ensure_dir(mm_trim_slash(to_root), error)) {
                return Result::Failed;
            }
        }
        for (const Item & item : items) {
            if (stop_) {
                return Result::Cancelled;
            }
            {
                std::lock_guard<std::mutex> lock(m_);
                state_.file = item.label;
            }
            uint64_t        now_size = 0;
            std::error_code ec;
            if (!item.skip && restore && sink->size(item.dst, now_size)) {
                // there since the listing (a preset saved meanwhile): a load back never overwrites
                std::lock_guard<std::mutex> lock(m_);
                state_.skipped++;
                state_.bytes_total -= std::min(state_.bytes_total, item.size);
            } else if (!item.skip && roots.mode == "copy" && !mm_local_size(item.src, now_size) &&
                std::filesystem::is_directory(mm_trim_slash(roots.from[item.root]), ec)) {
                // gone since the listing (a preset deleted meanwhile), its folder still there: a backup
                // has nothing to take. A folder that is gone (a drive pulled) fails in copy_one.
                std::lock_guard<std::mutex> lock(m_);
                state_.bytes_total -= std::min(state_.bytes_total, item.size);
            } else if (item.check) {
                uint64_t        read_bytes = 0;
                const MmCompare c          = mm_compare_files(item.src, item.dst, stop_, [&](uint64_t n) {
                    read_bytes += n;
                    count_bytes(n);
                });
                if (c == MmCompare::Stopped) {
                    return Result::Cancelled;
                }
                if (c == MmCompare::Same) {
                    std::lock_guard<std::mutex> lock(m_);
                    state_.skipped++;
                } else {
                    // the same size, other bytes: the source's go over them, and its bytes count again
                    std::printf("ps5sd: model move: %s on the drive has other bytes; copied over it\n", item.label.c_str());
                    {
                        std::lock_guard<std::mutex> lock(m_);
                        state_.bytes_total += read_bytes;
                    }
                    const Result r = copy_one(*sink, item, roots, error);
                    if (r != Result::Done) {
                        return r;
                    }
                }
            } else if (!item.skip) {
                const Result r = copy_one(*sink, item, roots, error);
                if (r != Result::Done) {
                    return r;
                }
            }
            std::lock_guard<std::mutex> lock(m_);
            state_.files_done++;
        }
        emit();
        if (!move) {
            // a copy and a load back are done here: nothing is switched, nothing deleted
            std::lock_guard<std::mutex> lock(m_);
            state_.file = "";
            return Result::Done;
        }

        // the last place to stop: the commit is the point of no return
        if (stop_) {
            return Result::Cancelled;
        }
        if (hooks_.commit) {
            std::string ce;
            if (!hooks_.commit(to_id, roots.what, ce)) {
                error = ce.empty() ? "The new place could not be saved." : ce;
                return Result::Failed;
            }
        }

        // the sources go
        set_phase("deleting");
        std::vector<uint64_t>    failed(roots.from.size(), 0);
        std::vector<std::string> first_error(roots.from.size());
        for (const Item & item : items) {
            std::string re;
            if (!sink->remove(item.src, re)) {
                if (failed[item.root]++ == 0) {
                    first_error[item.root] = re;
                }
            }
        }
        std::string warning;
        for (size_t i = 0; i < roots.from.size(); i++) {
            if (failed[i] > 0) {
                warning += (warning.empty() ? "" : " ") + std::to_string(failed[i]) + " files could not be deleted from " +
                           mm_trim_slash(roots.from[i]) + ": " + first_error[i];
            }
            remove_empty_dirs(roots.from[i]);
        }
        std::lock_guard<std::mutex> lock(m_);
        state_.file    = "";
        state_.warning = warning;
        return Result::Done;
    }

    // n more bytes copied or compared; the state goes out at most once a second.
    void count_bytes(uint64_t n) {
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(m_);
            state_.bytes_done += n;
            const auto now = std::chrono::steady_clock::now();
            if (now - last_emit_ >= std::chrono::seconds(1)) {
                last_emit_ = now;
                due        = true;
            }
        }
        if (due) {
            emit();
        }
    }

    // One file to the destination, and its size checked. Done, or Failed with
    // error, or Cancelled.
    Result copy_one(MoveSink & sink, const Item & item, const MoveRoots & roots, std::string & error) {
        const std::string from_root = mm_trim_slash(roots.from[item.root]);
        const std::string gone      = item.rel + " is gone from " + from_root + ".";
        uint64_t          now_size  = 0;
        if (!mm_local_size(item.src, now_size)) {
            error = gone;
            return Result::Failed;
        }
        const size_t slash = item.dst.rfind('/');
        if (slash != std::string::npos && !sink.ensure_dir(item.dst.substr(0, slash), error)) {
            return Result::Failed;
        }
        uint64_t file_bytes = 0;
        auto     progress   = [&](uint64_t n) {
            file_bytes += n;
            count_bytes(n);
        };
        std::string put_error;
        if (!sink.put(item.src, item.dst, stop_, progress, put_error)) {
            if (stop_) {
                return Result::Cancelled;
            }
            if (!mm_local_size(item.src, now_size)) {
                error = gone;
            } else {
                error = put_error.empty() ? "The copy of " + item.label + " failed." : put_error;
                if (file_bytes >= 4294967295ull) {
                    error += " A FAT32 drive holds no file of 4 GB or more; use exFAT.";
                }
            }
            return Result::Failed;
        }
        uint64_t have = 0;
        sink.size(item.dst, have);
        if (have != item.size) {
            error = "The copy of " + item.label + " has " + std::to_string(have) + " bytes, not " +
                    std::to_string(item.size) + ".";
            return Result::Failed;
        }
        return Result::Done;
    }

    // The empty folders under root, the deepest first; root itself stays.
    static void remove_empty_dirs(const std::string & root_in) {
        namespace fs           = std::filesystem;
        const std::string root = mm_trim_slash(root_in);
        std::error_code   ec;
        if (!fs::is_directory(root, ec)) {
            return;
        }
        std::vector<std::string> dirs;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            if (it->is_directory(e2) && !e2 && !it->is_symlink(e2)) {
                dirs.push_back(it->path().string());
            }
        }
        std::sort(dirs.begin(), dirs.end(), [](const std::string & a, const std::string & b) { return a.size() > b.size(); });
        for (const std::string & dir : dirs) {
            std::error_code e3;
            if (fs::is_empty(dir, e3) && !e3) {
                fs::remove(dir, e3);
            }
        }
    }

    MoveHooks                               hooks_;
    uint64_t                                skip_min_;
    mutable std::mutex                      m_;
    std::thread                             thread_;
    bool                                    running_ = false;  // guarded by m_
    std::atomic<bool>                       stop_{ false };
    MoveState                               state_;  // guarded by m_
    std::chrono::steady_clock::time_point   started_{}, last_emit_{};
};

}  // namespace ps5sd
