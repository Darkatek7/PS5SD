// Moves the models and the LoRAs to another drive: the extended storage
// (/mnt/ext0, /mnt/ext1, the M.2 slot) or a USB drive, and back. Both, or only
// one of the two (plan_move): each has its own drive (storage.hpp).
//
// The files are copied first, each one through <name>.part and a rename, and
// checked by their size. Only when all of them are there does the move commit
// (the caller writes storage.txt and switches the app's folders), and only
// then are the sources deleted. A move that fails or is stopped before the
// commit leaves the sources as they were. The copies that are complete stay on
// the destination, so the next run skips them (same name, same size) and goes
// on from there.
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
// A file on the destination with the source's size counts as copied (an earlier
// move that stopped) only from this size on. A smaller one (an info file, a
// preview) is copied again: it may have been changed in between, to the same length.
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
    std::string state = "idle";  // idle, preparing, copying, deleting, done, failed, cancelled
    std::string from, to;        // drive ids; from is where the first kind of what was
    std::vector<std::string> what;  // the kinds that move: "models", "loras"
    std::string file;            // the one being copied, from its root: "models/diffusion_models/x.gguf"
    std::string error, warning;
    uint64_t    files_total = 0, files_done = 0, skipped = 0;
    uint64_t    bytes_total = 0, bytes_done = 0;  // the bytes to copy, without the skipped files
    double      seconds = 0;                      // since the start, frozen at the end
};

// GET models/move (the caller's route).
inline std::string move_state_json(const MoveState & s) {
    const nlohmann::json j = { { "state", s.state },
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

// from[i] moves to to[i], and what[i] names its kind ("models", "loras").
// to_drive_path is what free_space is asked about ("/data", "/mnt/ext1").
struct MoveRoots {
    std::vector<std::string> from, to, what;
    std::string              to_drive_path;
};

// What a request for a move comes to.
struct MovePlan {
    std::vector<std::string> what;  // the kinds that move, models first
    std::string              from;  // the drive of the first of them
    StorageDrives            after; // where both kinds are once it is committed
    MoveRoots                roots;
};

// "the models", "the LoRAs" or "the models and LoRAs" (an empty list: both).
inline std::string move_what_text(const std::vector<std::string> & what) {
    const bool models = what.empty() || std::find(what.begin(), what.end(), "models") != what.end();
    const bool loras  = what.empty() || std::find(what.begin(), what.end(), "loras") != what.end();
    return models && loras ? "the models and LoRAs" : loras ? "the LoRAs" : "the models";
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
    bool models = asked.empty(), loras = asked.empty();
    for (const std::string & kind : asked) {
        if (kind == "models") {
            models = true;
        } else if (kind == "loras") {
            loras = true;
        } else {
            error = "what names \"" + kind + "\"; it is a list of \"models\" and \"loras\"";
            return false;
        }
    }
    const std::vector<std::string> wanted = models && loras ? std::vector<std::string>{ "models", "loras" }
                                            : models        ? std::vector<std::string>{ "models" }
                                                            : std::vector<std::string>{ "loras" };
    plan.after = now;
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
        (kind == "models" ? plan.after.models : plan.after.loras) = to;
    }
    if (plan.what.empty()) {
        error = move_what_text(wanted) + " are on " + to + " already";
        return false;
    }
    plan.roots.to_drive_path = to == "console" ? console : mnt + "/" + to;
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
        if (roots.from.empty() || roots.from.size() != roots.to.size() ||
            (!roots.what.empty() && roots.what.size() != roots.from.size())) {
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
        std::printf("ps5sd: model move %s to %s: %s%s%s\n", from_id.c_str(), to_id.c_str(), last.state.c_str(),
                    last.error.empty() ? "" : ": ", last.error.c_str());
        if (hooks_.on_state) {
            run_guarded("model move: on_state", [&] { hooks_.on_state(last); });
        }
    }

    // Every regular file under root, with its folder's names, in the order of
    // the relative path. False with error when a folder cannot be read; a root
    // that is not there has no files.
    static bool list_root(const std::string & root_in, size_t index, std::string label, std::vector<Item> & out,
                          std::string & error) {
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
        emit();
        if (hooks_.enter_standby) {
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
            if (!list_root(roots.from[i], i, label_of(roots.from[i], i), items, error)) {
                return Result::Failed;
            }
        }
        uint64_t skipped = 0, bytes_total = 0;
        for (Item & item : items) {
            item.dst = mm_trim_slash(roots.to[item.root]) + "/" + item.rel;
            uint64_t have = 0;
            item.skip     = item.size >= skip_min_ && sink->size(item.dst, have) && have == item.size;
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

        // the room on the destination (nothing to copy needs none)
        uint64_t free_bytes = 0;
        if (bytes_total > 0 && hooks_.free_space && hooks_.free_space(roots.to_drive_path, free_bytes, e) &&
            bytes_total + kSpaceMargin > free_bytes) {
            error = "Not enough space on " + to_id + ": the move needs " + gigabytes_text(bytes_total) + ", " +
                    gigabytes_text(free_bytes) + " are free.";
            return Result::Failed;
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
            if (!item.skip) {
                const Result r = copy_one(*sink, item, roots, error);
                if (r != Result::Done) {
                    return r;
                }
            }
            std::lock_guard<std::mutex> lock(m_);
            state_.files_done++;
        }
        emit();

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
