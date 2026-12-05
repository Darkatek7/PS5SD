// Host test for model_move.hpp: the move of the models and the LoRAs to another
// drive (the copy, the skip rule, the space check, the commit, the delete, the
// failures and the stop), against temporary folders and LocalMoveSink, and
// against sinks that fail or are slow. Drive ids, drive roots and storage.txt
// are in test_storage.cpp.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "model_move.hpp"

using namespace ps5sd;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const std::string & what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

void write(const fs::path & p, const std::string & text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}

std::string read(const fs::path & p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// "n" bytes that tell the files apart.
std::string bytes_of(char c, size_t n) {
    return std::string(n, c);
}

size_t files_under(const fs::path & dir) {
    size_t          n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file()) {
            n++;
        }
    }
    return n;
}

bool has_part(const fs::path & dir) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (it->is_regular_file() && name.size() > 5 && name.compare(name.size() - 5, 5, ".part") == 0 &&
            name.find("x.gguf.part") == std::string::npos) {
            return true;
        }
    }
    return false;
}

bool wait_idle(const ModelMover & mover, int seconds = 20) {
    for (int i = 0; i < seconds * 100; i++) {
        if (!mover.running()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool wait_until(const std::function<bool()> & f, int seconds = 10) {
    for (int i = 0; i < seconds * 100; i++) {
        if (f()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// A sink around LocalMoveSink that a test can change: hook sees every put
// (call number from 1) and answers true or false itself, or nothing to let
// LocalMoveSink do it.
class TestSink : public MoveSink {
  public:
    using PutHook = std::function<std::optional<bool>(int call, const std::string & src, const std::string & dst,
                                                      const std::atomic<bool> & stop,
                                                      const std::function<void(uint64_t)> & progress, std::string & error)>;
    using RemoveHook = std::function<std::optional<bool>(const std::string & path, std::string & error)>;

    explicit TestSink(std::atomic<int> & puts, PutHook hook = nullptr, RemoveHook remove_hook = nullptr)
        : puts_(puts), hook_(std::move(hook)), remove_hook_(std::move(remove_hook)) {}

    bool ensure_dir(const std::string & dir, std::string & error) override { return inner_.ensure_dir(dir, error); }
    bool size(const std::string & path, uint64_t & out) override { return inner_.size(path, out); }
    bool put(const std::string & src, const std::string & dst, const std::atomic<bool> & stop,
             const std::function<void(uint64_t)> & progress, std::string & error) override {
        const int call = ++puts_;
        if (hook_) {
            const std::optional<bool> r = hook_(call, src, dst, stop, progress, error);
            if (r) {
                return *r;
            }
        }
        return inner_.put(src, dst, stop, progress, error);
    }
    bool remove(const std::string & path, std::string & error) override {
        if (remove_hook_) {
            const std::optional<bool> r = remove_hook_(path, error);
            if (r) {
                return *r;
            }
        }
        return inner_.remove(path, error);
    }

  private:
    LocalMoveSink       inner_;
    std::atomic<int> &  puts_;
    PutHook             hook_;
    RemoveHook          remove_hook_;
};

// The folders of one test and the hooks that count.
struct Env {
    fs::path base, from_models, from_loras, to_models, to_loras;
    MoveRoots roots;

    std::atomic<int> enter{ 0 }, leave{ 0 }, commits{ 0 }, puts{ 0 }, sinks{ 0 };
    std::atomic<bool> commit_saw_all{ false };
    bool              enter_ok = true, commit_ok = true, throw_in_commit = false;
    std::string       commit_to;
    std::vector<std::string> commit_what;
    std::string       storage_file;   // set: the commit writes it (write_storage_drives), as the app does
    StorageDrives     storage_after;  // what it writes
    bool              free_known = true;
    uint64_t          free_bytes = 100ull * 1000 * 1000 * 1000;
    std::string       free_path;
    TestSink::PutHook    put_hook;
    TestSink::RemoveHook remove_hook;
    bool                 no_sink = false;
    ModelMover *         self    = nullptr;
    std::mutex           m;
    std::vector<MoveState> states;
    std::vector<std::string> expected_at_commit;  // destination files that must be there at the commit

    explicit Env(const std::string & name) {
        base = fs::temp_directory_path() / ("ps5sd-test-move-" + name);
        fs::remove_all(base);
        from_models = base / "from" / "models";
        from_loras  = base / "from" / "loras";
        to_models   = base / "to" / "models";
        to_loras    = base / "to" / "loras";
        fs::create_directories(base / "from");
        roots.from          = { from_models.string(), from_loras.string() };
        roots.to            = { to_models.string(), to_loras.string() };
        roots.what          = { "models", "loras" };
        roots.to_drive_path = "/mnt/ext1";
    }
    ~Env() { fs::remove_all(base); }

    MoveHooks hooks() {
        MoveHooks h;
        h.enter_standby = [this](std::string & error) {
            enter++;
            if (!enter_ok) {
                error = "The model is busy.";
            }
            return enter_ok;
        };
        h.leave_standby = [this] { leave++; };
        h.commit        = [this](const std::string & to, const std::vector<std::string> & what, std::string & error) {
            commits++;
            commit_to   = to;
            commit_what = what;
            if (!storage_file.empty() && commit_ok && !throw_in_commit && !write_storage_drives(storage_file, storage_after)) {
                error = "storage.txt cannot be written.";
                return false;
            }
            bool all  = true;
            for (const std::string & f : expected_at_commit) {
                all = all && fs::exists(f);
            }
            commit_saw_all = all;
            if (throw_in_commit) {
                throw std::runtime_error("storage.txt exploded");
            }
            if (!commit_ok) {
                error = "storage.txt cannot be written.";
            }
            return commit_ok;
        };
        h.free_space = [this](const std::string & path, uint64_t & out, std::string &) {
            free_path = path;
            out       = free_bytes;
            return free_known;
        };
        h.make_sink = [this](std::string & error) -> std::unique_ptr<MoveSink> {
            sinks++;
            if (no_sink) {
                error = "no drive";
                return nullptr;
            }
            return std::make_unique<TestSink>(puts, put_hook, remove_hook);
        };
        h.on_state = [this](const MoveState & s) {
            if (self) {
                self->state();  // a hook may ask for the state itself (no deadlock)
            }
            std::lock_guard<std::mutex> lock(m);
            states.push_back(s);
        };
        return h;
    }

    // Start and wait.
    bool run(ModelMover & mover, const std::string & from_id = "console", const std::string & to_id = "ext1") {
        std::string error;
        if (!mover.start(from_id, to_id, roots, error)) {
            std::printf("  start: %s\n", error.c_str());
            return false;
        }
        return wait_idle(mover);
    }
};

// The usual files: 8 in all.
uint64_t make_files(Env & e) {
    write(e.from_models / "diffusion_models" / "a.gguf", bytes_of('a', 1000));
    write(e.from_models / "diffusion_models" / "a.json", bytes_of('j', 40));
    write(e.from_models / "diffusion_models" / "a.preview.png", bytes_of('p', 90));
    write(e.from_models / "vae" / "v.safetensors", bytes_of('v', 300));
    write(e.from_models / ".hidden", bytes_of('h', 7));
    write(e.from_models / "x.gguf.part", bytes_of('x', 123));
    write(e.from_loras / "l.safetensors", bytes_of('l', 500));
    write(e.from_loras / "sub" / "m.safetensors", bytes_of('m', 250));
    fs::create_directories(e.from_models / "empty" / "deeper");
    return 1000 + 40 + 90 + 300 + 7 + 123 + 500 + 250;
}

bool phases_in_order(const std::vector<MoveState> & states, const std::vector<std::string> & want) {
    size_t at = 0;
    for (const MoveState & s : states) {
        if (at < want.size() && s.state == want[at]) {
            at++;
        }
    }
    return at == want.size();
}

void test_local_sink() {
    const fs::path base = fs::temp_directory_path() / "ps5sd-test-move-sink";
    fs::remove_all(base);
    LocalMoveSink      sink;
    std::atomic<bool>  stop{ false };
    std::string        error;
    uint64_t           size = 0;

    check(sink.ensure_dir((base / "a" / "b" / "c").string(), error) && fs::is_directory(base / "a" / "b" / "c"),
          "ensure_dir with parents");
    check(sink.ensure_dir((base / "a" / "b" / "c").string(), error), "ensure_dir twice");
    write(base / "file", "abc");
    check(!sink.ensure_dir((base / "file" / "x").string(), error) && !error.empty(), "no folder under a file");
    check(sink.size((base / "file").string(), size) && size == 3 && !sink.size((base / "nope").string(), size) &&
              !sink.size((base / "a").string(), size),
          "size: a file, none, a folder");

    // 20 MB: three blocks of 8 MiB
    std::string big(20u * 1000 * 1000, 'q');
    for (size_t i = 0; i < big.size(); i += 4099) {
        big[i] = static_cast<char>('a' + i % 26);
    }
    write(base / "big", big);
    uint64_t seen = 0;
    int      blocks = 0;
    auto     progress = [&](uint64_t n) {
        seen += n;
        blocks++;
    };
    check(sink.put((base / "big").string(), (base / "a" / "big").string(), stop, progress, error) &&
              read(base / "a" / "big") == big && seen == big.size() && blocks == 3 && !fs::exists(base / "a" / "big.part"),
          "put: all bytes, three blocks, no .part: " + error);

    write(base / "a" / "small", "old and longer content");
    write(base / "small", "new");
    check(sink.put((base / "small").string(), (base / "a" / "small").string(), stop, nullptr, error) &&
              read(base / "a" / "small") == "new",
          "put over a file of another size, no progress function");

    stop = true;
    check(!sink.put((base / "big").string(), (base / "a" / "stopped").string(), stop, progress, error) && error == "stopped" &&
              !fs::exists(base / "a" / "stopped") && !fs::exists(base / "a" / "stopped.part"),
          "stop: stopped, no .part: " + error);
    stop = false;
    check(!sink.put((base / "nope").string(), (base / "a" / "nope").string(), stop, progress, error) && !error.empty() &&
              !fs::exists(base / "a" / "nope.part") && !fs::exists(base / "a" / "nope"),
          "no source: no .part");
    check(!sink.put((base / "file").string(), (base / "missing-dir" / "x").string(), stop, progress, error) && !error.empty(),
          "no destination folder");

    check(sink.remove((base / "file").string(), error) && !fs::exists(base / "file"), "remove");
    check(sink.remove((base / "file").string(), error), "remove of a file that is not there is no failure");

    // FtpMoveSink: what needs no ftpsrv
    FtpMoveSink ftp;
    check(ftp.ensure_dir((base / "a").string(), error), "ftp sink: a folder that is there");
    check(ftp.remove((base / "not-there").string(), error), "ftp sink: remove of nothing");
    write(base / "ftp-file", "xyz");
    check(ftp.size((base / "ftp-file").string(), size) && size == 3, "ftp sink: size of a local file");
    check(ftp.remove((base / "ftp-file").string(), error) && !fs::exists(base / "ftp-file"), "ftp sink: remove of a local file");
    fs::remove_all(base);
}

void test_full_move() {
    Env      e("full");
    const uint64_t total = make_files(e);
    e.free_known = false;  // not known: the move goes on
    for (const char * f : { "diffusion_models/a.gguf", "diffusion_models/a.json", "diffusion_models/a.preview.png",
                            "vae/v.safetensors", ".hidden", "x.gguf.part" }) {
        e.expected_at_commit.push_back((e.to_models / f).string());
    }
    e.expected_at_commit.push_back((e.to_loras / "l.safetensors").string());
    e.expected_at_commit.push_back((e.to_loras / "sub" / "m.safetensors").string());

    ModelMover mover(e.hooks(), 0);
    e.self = &mover;
    check(mover.state().state == "idle" && !mover.running(), "idle at first");
    check(e.run(mover), "the move runs and ends");
    const MoveState s = mover.state();
    check(s.state == "done" && s.error.empty() && s.warning.empty(), "done: " + move_state_json(s));
    check(s.from == "console" && s.to == "ext1" && s.file.empty(), "from, to, no file at the end");
    check(s.files_total == 8 && s.files_done == 8 && s.skipped == 0, "file counts: " + move_state_json(s));
    check(s.bytes_total == total && s.bytes_done == total, "byte counts: " + move_state_json(s));
    check(s.seconds >= 0 && s.seconds < 60, "seconds");
    const double frozen = s.seconds;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    check(mover.state().seconds == frozen, "seconds are frozen at the end");

    check(read(e.to_models / "diffusion_models" / "a.gguf") == bytes_of('a', 1000) &&
              read(e.to_models / "diffusion_models" / "a.json") == bytes_of('j', 40) &&
              read(e.to_models / "diffusion_models" / "a.preview.png") == bytes_of('p', 90) &&
              read(e.to_models / "vae" / "v.safetensors") == bytes_of('v', 300) &&
              read(e.to_models / ".hidden") == bytes_of('h', 7) && read(e.to_models / "x.gguf.part") == bytes_of('x', 123) &&
              read(e.to_loras / "l.safetensors") == bytes_of('l', 500) &&
              read(e.to_loras / "sub" / "m.safetensors") == bytes_of('m', 250),
          "all files on the destination, with their bytes");
    check(files_under(e.to_models) == 6 && files_under(e.to_loras) == 2, "nothing else on the destination");
    check(e.commits == 1 && e.commit_to == "ext1" && e.commit_saw_all, "commit once, to ext1, after all copies");
    check(e.enter == 1 && e.leave == 1, "standby once each");
    check(files_under(e.from_models) == 0 && files_under(e.from_loras) == 0, "sources gone");
    check(fs::is_directory(e.from_models) && fs::is_directory(e.from_loras), "the roots stay");
    check(!fs::exists(e.from_models / "diffusion_models") && !fs::exists(e.from_models / "vae") &&
              !fs::exists(e.from_models / "empty") && !fs::exists(e.from_loras / "sub"),
          "empty folders gone, deepest first");
    check(e.free_path == "/mnt/ext1", "free space asked for the drive's path");
    check(!has_part(e.base), "no .part left");
    {
        std::lock_guard<std::mutex> lock(e.m);
        check(phases_in_order(e.states, { "preparing", "copying", "deleting", "done" }), "on_state: the phases in order");
        check(e.states.back().state == "done", "on_state: the last is done");
    }

    // the same mover moves back
    e.expected_at_commit.clear();
    std::swap(e.roots.from, e.roots.to);
    check(e.run(mover, "ext1", "console") && mover.state().state == "done" && mover.state().files_done == 8 &&
              e.commits == 2 && e.commit_to == "console" && files_under(e.from_models) == 6,
          "and back again with the same mover: " + move_state_json(mover.state()));
}

void test_skip_and_overwrite() {
    Env e("skip");
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_models / "b.gguf", bytes_of('b', 200));
    write(e.from_models / "c.gguf", bytes_of('c', 80));
    write(e.from_loras / "l.safetensors", bytes_of('l', 50));
    write(e.to_models / "a.gguf", bytes_of('S', 100));  // the same size, other bytes: copied over
    write(e.to_models / "b.gguf", bytes_of('O', 10));   // another size: replaced
    write(e.to_models / "c.gguf", bytes_of('c', 80));   // the same bytes: skipped
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover), "runs");
    const MoveState s = mover.state();
    // a.gguf is read (100), then copied (100); c.gguf is only read (80)
    check(s.state == "done" && s.files_total == 4 && s.files_done == 4 && s.skipped == 1 && s.bytes_total == 530 &&
              s.bytes_done == 530,
          "counts: " + move_state_json(s));
    check(read(e.to_models / "a.gguf") == bytes_of('a', 100), "the same-size file with other bytes was copied over");
    check(read(e.to_models / "b.gguf") == bytes_of('b', 200) && read(e.to_loras / "l.safetensors") == bytes_of('l', 50),
          "the other-size file was overwritten");
    check(read(e.to_models / "c.gguf") == bytes_of('c', 80), "the same file stays");
    check(e.puts == 3, "three puts: " + std::to_string(e.puts.load()));
    check(files_under(e.from_models) == 0 && files_under(e.from_loras) == 0, "the skipped source is deleted too");
}

void test_small_files_copied_again() {
    Env e("small");
    const std::string big(static_cast<size_t>(kMoveSkipMin), 'B');
    write(e.from_models / "big.gguf", big);
    write(e.from_models / "big.json", bytes_of('n', 40));   // an info file whose notes changed
    write(e.to_models / "big.gguf", big);                    // a copy of an earlier run: kept
    write(e.to_models / "big.json", bytes_of('o', 40));      // the same length, old notes: copied again
    ModelMover mover(e.hooks());
    check(e.run(mover), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.skipped == 1 && s.bytes_total == kMoveSkipMin + 40 && e.puts == 1,
          "only the large file is skipped, after it was read: " + move_state_json(s));
    check(read(e.to_models / "big.json") == bytes_of('n', 40), "the small file was copied again");
    check(read(e.to_models / "big.gguf") == big, "the large same file was skipped");
}

// A move deletes the source, so a large file of the same name and size on the drive counts only with the same
// bytes (an old copy of a file that changed since: one byte is enough). A copy keeps the size rule: it deletes
// nothing.
void test_same_size_other_bytes() {
    const size_t      n   = static_cast<size_t>(kMoveSkipMin) + 4096;
    const std::string now(n, 'x');
    std::string       old = now;
    old[kMoveBlock + 12345] = 'y';  // in the second block

    Env e("samesize");
    write(e.from_loras / "style.safetensors", now);
    write(e.to_loras / "style.safetensors", old);
    write(e.from_loras / "same.safetensors", now);
    write(e.to_loras / "same.safetensors", now);
    ModelMover mover(e.hooks());
    check(e.run(mover), "runs");
    MoveState s = mover.state();
    check(s.state == "done" && s.skipped == 1 && e.puts == 1 && e.commits == 1, "one copied, one skipped: " + move_state_json(s));
    check(read(e.to_loras / "style.safetensors") == now, "the source's bytes are on the drive");
    check(read(e.to_loras / "same.safetensors") == now, "the same file stays");
    check(files_under(e.from_loras) == 0, "the sources go after the commit");
    // both read in full (same: n; style: two blocks until the difference), style copied too
    check(s.bytes_total == s.bytes_done && s.bytes_done == n + 2 * kMoveBlock + n,
          "the bytes read and copied: " + move_state_json(s));
    check(!has_part(e.base), "no .part");

    // the compare itself: one byte, a file that is not there, a stop
    const std::string pa = (e.base / "a.bin").string(), pb = (e.base / "b.bin").string();
    write(pa, now);
    write(pb, old);
    std::atomic<bool> stop{ false };
    uint64_t          seen = 0;
    auto              count = [&](uint64_t k) { seen += k; };
    check(mm_compare_files(pa, pa, stop, count) == MmCompare::Same && seen == n, "a file is the same as itself, all read");
    seen = 0;
    check(mm_compare_files(pa, pb, stop, count) == MmCompare::Different && seen == 2 * kMoveBlock,
          "one byte differs, found in the second block: " + std::to_string(seen));
    check(mm_compare_files(pa, (e.base / "none.bin").string(), stop, count) == MmCompare::Different &&
              mm_compare_files((e.base / "none.bin").string(), pa, stop, count) == MmCompare::Different,
          "a file that is not there differs");
    write(e.base / "empty1.bin", "");
    write(e.base / "empty2.bin", "");
    check(mm_compare_files((e.base / "empty1.bin").string(), (e.base / "empty2.bin").string(), stop, count) == MmCompare::Same,
          "two empty files are the same");
    seen = 0;
    check(mm_compare_files(pa, pa, stop, [&](uint64_t k) {
              seen += k;
              stop = true;
          }) == MmCompare::Stopped &&
              seen == kMoveBlock,
          "a stop ends it after the block: " + std::to_string(seen));

    // a copy (a backup) skips by the size: the sources stay
    Env e3("samesize-copy");
    write(e3.from_loras / "style.safetensors", now);
    write(e3.to_loras / "style.safetensors", old);
    e3.roots.mode = "copy";
    ModelMover m3(e3.hooks());
    check(e3.run(m3), "runs (copy)");
    s = m3.state();
    check(s.state == "done" && s.skipped == 1 && e3.puts == 0 && s.bytes_total == 0, "the copy skips it: " + move_state_json(s));
    check(read(e3.from_loras / "style.safetensors") == now, "the source stays");
}

void test_space() {
    Env e("space");
    const uint64_t total = make_files(e);
    e.free_bytes         = total + kSpaceMargin - 1;
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover), "runs");
    MoveState s = mover.state();
    check(s.state == "failed" && s.error.rfind("Not enough space on ext1: the move needs ", 0) == 0 &&
              s.error.find("GB are free.") != std::string::npos,
          "failed with the text: " + s.error);
    check(files_under(e.to_models) == 0 && files_under(e.to_loras) == 0 && e.puts == 0, "nothing copied");
    check(e.commits == 0 && files_under(e.from_models) == 6 && files_under(e.from_loras) == 2, "no commit, sources intact");
    check(e.enter == 1 && e.leave == 1, "standby left again");
    check(s.files_total == 8 && s.bytes_total == total, "the counts of the listing are there: " + move_state_json(s));

    e.free_bytes = total + kSpaceMargin;  // exactly with the margin
    check(e.run(mover) && mover.state().state == "done" && e.commits == 1, "exactly the margin fits: " + move_state_json(mover.state()));

    // nothing left to copy needs no room
    Env e2("space2");
    write(e2.from_models / "a.gguf", bytes_of('a', 100));
    write(e2.to_models / "a.gguf", bytes_of('a', 100));
    e2.free_bytes = 0;
    ModelMover m2(e2.hooks(), 0);
    check(e2.run(m2) && m2.state().state == "done" && e2.commits == 1 && e2.puts == 0, "everything there already: no room needed");
}

void test_failing_sink() {
    Env e("fail");
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_models / "b.gguf", bytes_of('b', 200));
    write(e.from_loras / "c.safetensors", bytes_of('c', 300));
    e.put_hook = [](int call, const std::string &, const std::string & dst, const std::atomic<bool> &,
                    const std::function<void(uint64_t)> & progress, std::string & error) -> std::optional<bool> {
        if (call != 2) {
            return std::nullopt;
        }
        // writes a part of the file, then fails and cleans up as the contract says
        write(dst + ".part", bytes_of('z', 10));
        progress(10);
        std::filesystem::remove(dst + ".part");
        error = "the drive is full";
        return false;
    };
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover), "runs");
    MoveState s = mover.state();
    check(s.state == "failed" && s.error == "the drive is full", "failed: " + move_state_json(s));
    check(s.files_done == 1 && s.bytes_done == 110, "one file done: " + move_state_json(s));
    check(e.commits == 0, "no commit");
    check(files_under(e.from_models) == 2 && files_under(e.from_loras) == 1, "sources intact");
    check(read(e.to_models / "a.gguf") == bytes_of('a', 100) && !fs::exists(e.to_models / "b.gguf") && !has_part(e.base),
          "the first file stays, no .part");
    check(e.enter == 1 && e.leave == 1, "standby left");
    check(e.puts == 2, "stopped at the second put");

    // the next run, with a good sink: the first file is read (100), found the same and skipped
    e.put_hook = nullptr;
    check(e.run(mover), "second run");
    s = mover.state();
    check(s.state == "done" && s.skipped == 1 && s.files_total == 3 && s.files_done == 3 && s.bytes_total == 600 &&
              s.bytes_done == 600 && s.error.empty(),
          "done: " + move_state_json(s));
    check(e.commits == 1 && e.puts == 4 && e.enter == 2 && e.leave == 2, "commit once, standby again");
    check(read(e.to_models / "b.gguf") == bytes_of('b', 200) && read(e.to_loras / "c.safetensors") == bytes_of('c', 300) &&
              files_under(e.from_models) == 0 && files_under(e.from_loras) == 0,
          "all moved");

    // a copy whose size does not come out right
    Env e2("badsize");
    write(e2.from_models / "a.gguf", bytes_of('a', 100));
    e2.put_hook = [](int, const std::string &, const std::string & dst, const std::atomic<bool> &,
                     const std::function<void(uint64_t)> &, std::string &) -> std::optional<bool> {
        write(dst, bytes_of('a', 60));  // "succeeds" with a short file
        return true;
    };
    ModelMover m2(e2.hooks(), 0);
    check(e2.run(m2), "runs (2)");
    s = m2.state();
    check(s.state == "failed" && s.error == "The copy of models/a.gguf has 60 bytes, not 100.", "size check: " + s.error);
    check(e2.commits == 0 && read(e2.from_models / "a.gguf") == bytes_of('a', 100) && e2.leave == 1, "nothing deleted, no commit");
}

void test_vanishing_source() {
    {
        Env e("gone1");
        write(e.from_models / "a.gguf", bytes_of('a', 100));
        write(e.from_models / "b.gguf", bytes_of('b', 200));
        e.put_hook = [&e](int call, const std::string &, const std::string &, const std::atomic<bool> &,
                          const std::function<void(uint64_t)> &, std::string &) -> std::optional<bool> {
            if (call == 1) {
                fs::remove(e.from_models / "b.gguf");  // gone before its turn
            }
            return std::nullopt;
        };
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs");
        const MoveState s = mover.state();
        check(s.state == "failed" && s.error == "b.gguf is gone from " + e.from_models.string() + ".",
              "gone before the copy: " + s.error);
        check(e.commits == 0 && e.puts == 1 && read(e.from_models / "a.gguf") == bytes_of('a', 100) && e.leave == 1,
              "no commit, the other source intact");
    }
    {
        Env e("gone2");
        write(e.from_loras / "sub" / "a.safetensors", bytes_of('a', 100));
        e.put_hook = [&e](int, const std::string & src, const std::string &, const std::atomic<bool> &,
                          const std::function<void(uint64_t)> &, std::string & error) -> std::optional<bool> {
            fs::remove(src);  // gone while it is copied
            error = "cannot read " + src;
            return false;
        };
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs (2)");
        const MoveState s = mover.state();
        check(s.state == "failed" && s.error == "sub/a.safetensors is gone from " + e.from_loras.string() + ".",
              "gone during the copy: " + s.error);
    }
}

void test_cancel() {
    Env              e("cancel");
    std::atomic<bool> entered{ false };
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_models / "b.gguf", bytes_of('b', 100));
    e.put_hook = [&entered](int call, const std::string &, const std::string & dst, const std::atomic<bool> & stop,
                            const std::function<void(uint64_t)> &, std::string & error) -> std::optional<bool> {
        if (call != 2) {
            return std::nullopt;
        }
        write(dst + ".part", "half");
        entered = true;
        while (!stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        std::filesystem::remove(dst + ".part");
        error = "stopped";
        return false;
    };
    ModelMover mover(e.hooks(), 0);
    std::string error;
    check(mover.start("console", "ext1", e.roots, error), "started");
    check(wait_until([&] { return entered.load(); }), "the slow put began");
    check(mover.running() && mover.state().state == "copying" && mover.state().file == "models/b.gguf",
          "copying b: " + move_state_json(mover.state()));
    check(!mover.start("console", "ext1", e.roots, error) && !error.empty(), "start while running: false, " + error);
    check(!mover.start("console", "ext1", e.roots, error) && mover.state().file == "models/b.gguf", "the running move is not changed");
    mover.cancel();
    check(wait_idle(mover), "ends after cancel");
    const MoveState s = mover.state();
    check(s.state == "cancelled" && s.error.empty(), "cancelled: " + move_state_json(s));
    check(e.commits == 0 && files_under(e.from_models) == 2 && !has_part(e.base), "no commit, sources intact, no .part");
    check(e.enter == 1 && e.leave == 1, "standby left");
    check(read(e.to_models / "a.gguf") == bytes_of('a', 100) && !fs::exists(e.to_models / "b.gguf"), "the first copy stays");

    // a cancel while nothing runs does not hurt the next move
    mover.cancel();
    e.put_hook = nullptr;
    check(e.run(mover) && mover.state().state == "done" && mover.state().skipped == 1, "the next move is not cancelled");

    // cancel at the very start (while the model is unloaded)
    Env               e2("cancel2");
    write(e2.from_models / "a.gguf", bytes_of('a', 100));
    std::atomic<bool> in_standby{ false }, go{ false };
    MoveHooks         h = e2.hooks();
    h.enter_standby     = [&](std::string &) {
        e2.enter++;
        in_standby = true;
        while (!go) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    };
    ModelMover m2(h, 0);
    check(m2.start("console", "ext1", e2.roots, error), "started (2)");
    check(wait_until([&] { return in_standby.load(); }), "in standby");
    check(m2.state().state == "preparing", "preparing");
    m2.cancel();
    go = true;
    check(wait_idle(m2) && m2.state().state == "cancelled" && e2.puts == 0 && e2.leave == 1 && e2.commits == 0,
          "cancelled while preparing: " + move_state_json(m2.state()));

    // the destructor stops a running move and waits for it
    Env               e3("cancel3");
    std::atomic<bool> entered3{ false };
    write(e3.from_models / "a.gguf", bytes_of('a', 100));
    e3.put_hook = [&entered3](int, const std::string &, const std::string &, const std::atomic<bool> & stop,
                              const std::function<void(uint64_t)> &, std::string & err) -> std::optional<bool> {
        entered3 = true;
        while (!stop) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        err = "stopped";
        return false;
    };
    {
        ModelMover m3(e3.hooks(), 0);
        check(m3.start("console", "ext1", e3.roots, error), "started (3)");
        check(wait_until([&] { return entered3.load(); }), "slow put began (3)");
    }  // ~ModelMover
    check(e3.leave == 1 && e3.commits == 0 && files_under(e3.from_models) == 1, "destructor: stopped, standby left, nothing lost");
}

void test_commit() {
    Env e("commit");
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_loras / "l.safetensors", bytes_of('l', 10));
    e.commit_ok = false;
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover), "runs");
    MoveState s = mover.state();
    check(s.state == "failed" && s.error == "storage.txt cannot be written." && e.commits == 1, "failed: " + move_state_json(s));
    check(files_under(e.from_models) == 1 && files_under(e.from_loras) == 1, "sources intact");
    check(files_under(e.to_models) == 1 && files_under(e.to_loras) == 1, "copies stay");
    check(e.leave == 1 && s.files_done == 2, "standby left");

    // a commit that throws
    e.commit_ok        = true;
    e.throw_in_commit = true;
    check(e.run(mover), "runs (2)");
    s = mover.state();
    check(s.state == "failed" && s.error.find("storage.txt exploded") != std::string::npos && e.leave == 2 &&
              files_under(e.from_models) == 1,
          "an exception fails the move, standby left: " + s.error);

    // and then it goes through
    e.throw_in_commit = false;
    check(e.run(mover) && mover.state().state == "done" && files_under(e.from_models) == 0, "then done");
}

void test_fat32_hint() {
    const std::string hint = " A FAT32 drive holds no file of 4 GB or more; use exFAT.";
    {
        Env e("fat1");
        write(e.from_models / "big.gguf", bytes_of('a', 100));
        e.put_hook = [](int, const std::string &, const std::string &, const std::atomic<bool> &,
                        const std::function<void(uint64_t)> & progress, std::string & error) -> std::optional<bool> {
            progress(4294967295ull);
            error = "cannot write: File too large";
            return false;
        };
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs");
        const MoveState s = mover.state();
        check(s.state == "failed" && s.error == "cannot write: File too large" + hint, "the FAT32 hint: " + s.error);
    }
    {
        Env e("fat2");
        write(e.from_models / "small.gguf", bytes_of('a', 100));
        e.put_hook = [](int, const std::string &, const std::string &, const std::atomic<bool> &,
                        const std::function<void(uint64_t)> & progress, std::string & error) -> std::optional<bool> {
            progress(4294967294ull);
            error = "cannot write: disk error";
            return false;
        };
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs (2)");
        check(mover.state().error == "cannot write: disk error", "below 4 GB: no hint: " + mover.state().error);
    }
    {
        Env e("fat3");
        write(e.from_models / "a.gguf", bytes_of('a', 100));
        e.put_hook = [](int, const std::string &, const std::string &, const std::atomic<bool> &,
                        const std::function<void(uint64_t)> & progress, std::string & error) -> std::optional<bool> {
            progress(5000000000ull);
            error = "";  // a sink that says nothing
            return false;
        };
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs (3)");
        check(mover.state().error == "The copy of models/a.gguf failed." + hint, "no message from the sink: " + mover.state().error);
    }
}

void test_hooks_failing() {
    {
        Env e("standby");
        write(e.from_models / "a.gguf", bytes_of('a', 100));
        e.enter_ok = false;
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs");
        const MoveState s = mover.state();
        check(s.state == "failed" && s.error == "The model is busy.", "failed: " + move_state_json(s));
        check(e.enter == 1 && e.leave == 1 && e.sinks == 0 && e.commits == 0 && e.puts == 0, "leave_standby still called, nothing else");
        check(read(e.from_models / "a.gguf") == bytes_of('a', 100), "source intact");
    }
    {
        Env e("nosink");
        write(e.from_models / "a.gguf", bytes_of('a', 100));
        e.no_sink = true;
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs (2)");
        check(mover.state().state == "failed" && mover.state().error == "no drive" && e.leave == 1 && e.commits == 0,
              "no sink: failed: " + move_state_json(mover.state()));
    }
    {
        // nothing to move: the roots are not there
        Env e("nothing");
        ModelMover mover(e.hooks(), 0);
        check(e.run(mover), "runs (3)");
        const MoveState s = mover.state();
        check(s.state == "done" && s.files_total == 0 && s.files_done == 0 && e.commits == 1 && e.commit_to == "ext1",
              "no files: done, committed: " + move_state_json(s));
        check(fs::is_directory(e.to_models) && fs::is_directory(e.to_loras), "the destination folders are made");
    }
    {
        // no hooks but make_sink: all optional
        Env       e("minimal");
        write(e.from_models / "a.gguf", bytes_of('a', 100));
        MoveHooks h;
        h.make_sink = [&e](std::string &) -> std::unique_ptr<MoveSink> { return std::make_unique<TestSink>(e.puts); };
        ModelMover mover(h, 0);
        check(e.run(mover) && mover.state().state == "done" && files_under(e.to_models) == 1, "only make_sink set");
    }
}

void test_delete_warning() {
    Env e("warn");
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_models / "b.gguf", bytes_of('b', 100));
    write(e.from_loras / "l.safetensors", bytes_of('l', 10));
    e.remove_hook = [&e](const std::string & path, std::string & error) -> std::optional<bool> {
        if (path == (e.from_models / "a.gguf").string() || path == (e.from_models / "b.gguf").string()) {
            error = "Permission denied";
            return false;
        }
        return std::nullopt;
    };
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.error.empty() && e.commits == 1, "still done: " + move_state_json(s));
    check(s.warning == "2 files could not be deleted from " + e.from_models.string() + ": Permission denied",
          "the warning: " + s.warning);
    check(fs::exists(e.from_models / "a.gguf") && !fs::exists(e.from_loras / "l.safetensors"), "the others are deleted");
    check(fs::is_directory(e.from_models), "root stays");
}

void test_refused_starts() {
    Env e("refuse");
    write(e.from_models / "a.gguf", bytes_of('a', 100));
    write(e.from_loras / "l.safetensors", bytes_of('l', 10));
    ModelMover  mover(e.hooks());
    std::string error;

    check(!mover.start("ext1", "ext1", e.roots, error) && !error.empty(), "the same drive: " + error);
    check(!mover.start("console", "ext9", e.roots, error) && !mover.start("nowhere", "ext1", e.roots, error) &&
              !mover.start("", "ext1", e.roots, error),
          "not a drive");

    MoveRoots same = e.roots;
    same.to        = same.from;
    check(!mover.start("console", "ext1", same, error) && !error.empty(), "from == to: " + error);
    same.to = { e.roots.to[0], e.roots.from[1] };
    check(!mover.start("console", "ext1", same, error), "one folder the same");
    same.to = { e.roots.from[0] + "/", e.roots.to[1] };
    check(!mover.start("console", "ext1", same, error), "the same with a slash");
    same.to = { (e.from_models / "inside").string(), e.roots.to[1] };
    check(!mover.start("console", "ext1", same, error), "the destination inside the source");
    same.to = { e.roots.to[0], e.base.string() + "/from" };
    check(!mover.start("console", "ext1", same, error), "the source inside the destination");
    same.to = { e.roots.to[0] };
    check(!mover.start("console", "ext1", same, error), "different numbers of folders");
    same      = e.roots;
    same.what = { "models" };
    check(!mover.start("console", "ext1", same, error), "kinds that do not match the folders");
    same.from.clear();
    same.to.clear();
    check(!mover.start("console", "ext1", same, error), "no folders");

    check(!mover.running() && mover.state().state == "idle", "none of them started");
    check(e.enter == 0 && e.sinks == 0, "no hook called");
    check(read(e.from_models / "a.gguf") == bytes_of('a', 100) && read(e.from_loras / "l.safetensors") == bytes_of('l', 10),
          "the files are where they were");

    MoveHooks nosink;
    ModelMover m2(nosink, 0);
    check(!m2.start("console", "ext1", e.roots, error), "no make_sink");

    // /a and /ab are not nested
    check(!mm_overlap("/a", "/ab") && mm_overlap("/a", "/a/b") && mm_overlap("/a/b/", "/a") && mm_overlap("/a", "/a/"),
          "mm_overlap");
}

void test_state_json() {
    MoveState s;
    check(nlohmann::json::parse(move_state_json(s))["state"] == "idle", "idle");
    s.state       = "copying";
    s.from        = "console";
    s.to          = "ext1";
    s.file        = "models/vae/\xc3\xa4.safetensors";
    s.error       = "e";
    s.warning     = "w";
    s.files_total = 8;
    s.files_done  = 3;
    s.skipped     = 1;
    s.bytes_total = 5000000000ull;
    s.bytes_done  = 4294967296ull;
    s.seconds     = 12.5;
    const auto j  = nlohmann::json::parse(move_state_json(s));
    check(j.size() == 14, "fourteen fields: " + std::to_string(j.size()));
    check(j["mode"] == "move", "a move unless said otherwise");
    check(j["what"].is_array() && j["what"].empty(), "what: empty while nothing moves");
    s.what = { "loras" };
    check(nlohmann::json::parse(move_state_json(s))["what"] == nlohmann::json::array({ "loras" }), "what: the kinds");
    check(j["state"] == "copying" && j["from"] == "console" && j["to"] == "ext1" && j["file"] == s.file && j["error"] == "e" &&
              j["warning"] == "w",
          "the texts");
    check(j["files_total"] == 8 && j["files_done"] == 3 && j["skipped"] == 1 && j["bytes_total"] == 5000000000ull &&
              j["bytes_done"] == 4294967296ull && j["seconds"] == 12.5,
          "the numbers");
    s.file = "bad \xff byte";
    check(nlohmann::json::parse(move_state_json(s)).contains("file"), "a file name that is not UTF-8 does not throw");
}


// plan_move: which kinds move, from where, and where both are afterwards.
void test_plan() {
    MovePlan    p;
    std::string error;
    const StorageDrives both_console{ "console", "console" };

    check(plan_move("ext1", {}, both_console, p, error) && p.what == std::vector<std::string>({ "models", "loras" }) &&
              p.from == "console" && p.after.models == "ext1" && p.after.loras == "ext1",
          "no what: both");
    check(p.roots.from == std::vector<std::string>({ "/data/PS5SD/models", "/data/PS5SD/loras" }) &&
              p.roots.to == std::vector<std::string>({ "/mnt/ext1/PS5SD/models", "/mnt/ext1/PS5SD/loras" }) &&
              p.roots.what == p.what && p.roots.to_drive_path == "/mnt/ext1",
          "the folders of both");

    check(plan_move("usb1", { "loras" }, both_console, p, error) && p.what == std::vector<std::string>({ "loras" }) &&
              p.from == "console" && p.after.models == "console" && p.after.loras == "usb1" &&
              p.roots.from == std::vector<std::string>({ "/data/PS5SD/loras" }) &&
              p.roots.to == std::vector<std::string>({ "/mnt/usb1/PS5SD/loras" }) && p.roots.to_drive_path == "/mnt/usb1",
          "only the LoRAs");
    check(plan_move("ext0", { "models" }, both_console, p, error) && p.what == std::vector<std::string>({ "models" }) &&
              p.after.models == "ext0" && p.after.loras == "console",
          "only the models");
    check(plan_move("ext1", { "loras", "models", "loras" }, both_console, p, error) &&
              p.what == std::vector<std::string>({ "models", "loras" }),
          "any order, named twice: models first, each once");

    // apart already
    const StorageDrives apart{ "ext1", "usb1" };
    check(plan_move("console", {}, apart, p, error) && p.what == std::vector<std::string>({ "models", "loras" }) &&
              p.from == "ext1" && p.roots.from == std::vector<std::string>({ "/mnt/ext1/PS5SD/models", "/mnt/usb1/PS5SD/loras" }) &&
              p.roots.to == std::vector<std::string>({ "/data/PS5SD/models", "/data/PS5SD/loras" }) &&
              p.roots.to_drive_path == "/data" && p.after.models == "console" && p.after.loras == "console",
          "from two drives to one");
    check(plan_move("ext1", {}, apart, p, error) && p.what == std::vector<std::string>({ "loras" }) && p.from == "usb1" &&
              p.after.models == "ext1" && p.after.loras == "ext1",
          "a kind that is there already is left out");
    check(plan_move("usb1", {}, apart, p, error) && p.what == std::vector<std::string>({ "models" }) && p.from == "ext1" &&
              p.after.models == "usb1" && p.after.loras == "usb1",
          "and the other way round");

    // refused
    check(!plan_move("ext1", { "models" }, apart, p, error) && error == "the models are on ext1 already", "models there: " + error);
    check(!plan_move("usb1", { "loras" }, apart, p, error) && error == "the LoRAs are on usb1 already", "LoRAs there: " + error);
    check(!plan_move("console", {}, both_console, p, error) && error == "the models and LoRAs are on console already",
          "both there: " + error);
    check(!plan_move("ext1", { "presets" }, both_console, p, error) && error.find("presets") != std::string::npos,
          "a kind that is none: " + error);
    check(!plan_move("ext7", {}, both_console, p, error) && !plan_move("", { "loras" }, both_console, p, error) &&
              !plan_move("/mnt/ext1", {}, both_console, p, error),
          "a drive that is none");
    check(p.what.empty() && p.roots.from.empty(), "a refused plan is empty");

    check(move_what_text({ "models", "loras" }) == "the models and LoRAs" && move_what_text({ "loras" }) == "the LoRAs" &&
              move_what_text({ "models" }) == "the models" && move_what_text({}) == "the models and LoRAs",
          "move_what_text");
    check(move_what_text({ "presets" }) == "the presets" && move_what_text({ "loras", "presets" }) == "the LoRAs and presets" &&
              move_what_text({ "presets", "models" }) == "the models and presets" &&
              move_what_text({ "models", "loras", "presets" }) == "the models, LoRAs and presets",
          "move_what_text with the presets");
    check(p.roots.mode == "move", "a refused plan is a move");
    check(plan_move("ext1", { "loras" }, both_console, p, error) && p.roots.mode == "move" &&
              p.roots.to_ids == std::vector<std::string>({ "ext1" }) &&
              p.roots.to_paths == std::vector<std::string>({ "/mnt/ext1" }),
          "a move names its drive per folder");
}

// A tree with the drives of a console under base: base/data, base/mnt/ext1, base/mnt/usb1.
struct Drives {
    fs::path base;
    explicit Drives(const std::string & name) {
        base = fs::temp_directory_path() / ("ps5sd-test-move-" + name);
        fs::remove_all(base);
        fs::create_directories(base / "data" / "PS5SD");
        fs::create_directories(base / "mnt" / "ext1");
        fs::create_directories(base / "mnt" / "usb1");
    }
    ~Drives() { fs::remove_all(base); }
    std::string mnt() const { return (base / "mnt").string(); }
    std::string console() const { return (base / "data").string(); }
    fs::path    root(const std::string & drive) const { return drive_root(drive, mnt(), console()); }
    std::string storage() const { return (base / "data" / "PS5SD" / "storage.txt").string(); }
};

// Every file under dir with its bytes, by its relative path.
std::map<std::string, std::string> tree_of(const fs::path & dir) {
    std::map<std::string, std::string> out;
    std::error_code                    ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->is_regular_file()) {
            out[fs::relative(it->path(), dir).string()] = read(it->path());
        }
    }
    return out;
}

// Only the LoRAs move: the models and their drive stay as they are.
void test_loras_only() {
    Drives d("loras-only");
    Env    e("loras-only-env");
    write(d.root("console") / "models" / "diffusion_models" / "a.gguf", bytes_of('a', 1000));
    write(d.root("console") / "models" / "vae" / "v.safetensors", bytes_of('v', 300));
    write(d.root("console") / "loras" / "l.safetensors", bytes_of('l', 500));
    write(d.root("console") / "loras" / "l.json", bytes_of('j', 20));
    write(d.root("console") / "loras" / "sub" / "m.safetensors", bytes_of('m', 250));
    const auto models_before = tree_of(d.root("console") / "models");

    const StorageDrives now{ "console", "console" };
    check(write_storage_drives(d.storage(), now) && read(d.storage()) == "console\n", "storage.txt before");
    MovePlan    plan;
    std::string error;
    check(plan_move("usb1", { "loras" }, now, plan, error, d.mnt(), d.console()), "planned: " + error);
    e.roots         = plan.roots;
    e.storage_file  = d.storage();
    e.storage_after = plan.after;
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover, plan.from, "usb1"), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.what == std::vector<std::string>({ "loras" }) && s.from == "console" && s.to == "usb1" &&
              s.files_total == 3 && s.files_done == 3 && s.bytes_total == 770,
          "done, three files: " + move_state_json(s));
    check(e.commits == 1 && e.commit_to == "usb1" && e.commit_what == std::vector<std::string>({ "loras" }), "the commit names the LoRAs");
    check(read(d.storage()) == "console\nusb1\n" && read_storage_drives(d.storage()).models == "console" &&
              read_storage_drives(d.storage()).loras == "usb1",
          "storage.txt: the models' drive stays, the LoRAs' is new");
    check(tree_of(d.root("console") / "models") == models_before, "every file under models is as it was");
    check(!fs::exists(d.root("usb1") / "models"), "no models folder made on the drive");
    check(read(d.root("usb1") / "loras" / "l.safetensors") == bytes_of('l', 500) &&
              read(d.root("usb1") / "loras" / "l.json") == bytes_of('j', 20) &&
              read(d.root("usb1") / "loras" / "sub" / "m.safetensors") == bytes_of('m', 250),
          "the LoRAs and their info are on the drive");
    check(files_under(d.root("console") / "loras") == 0 && fs::is_directory(d.root("console") / "loras") &&
              !fs::exists(d.root("console") / "loras" / "sub"),
          "the old copies are gone, the folder stays");
    check(e.free_path == (fs::path(d.mnt()) / "usb1").string(), "the room asked of the drive: " + e.free_path);

    // the models follow later: from two drives to one, each kind from its own
    const StorageDrives apart = read_storage_drives(d.storage());
    check(plan_move("ext1", {}, apart, plan, error, d.mnt(), d.console()) && plan.what.size() == 2, "both to ext1: " + error);
    Env e2("loras-only-env2");
    e2.roots         = plan.roots;
    e2.storage_file  = d.storage();
    e2.storage_after = plan.after;
    ModelMover m2(e2.hooks(), 0);
    check(e2.run(m2, plan.from, "ext1"), "runs");
    const MoveState s2 = m2.state();
    check(s2.state == "done" && s2.what == std::vector<std::string>({ "models", "loras" }) && s2.from == "console" &&
              s2.files_total == 5 && s2.bytes_total == 2070,
          "done from two drives: " + move_state_json(s2));
    check(read(d.storage()) == "ext1\n", "storage.txt: one line again");
    check(tree_of(d.root("ext1") / "models") == models_before && files_under(d.root("ext1") / "loras") == 3 &&
              files_under(d.root("console") / "models") == 0 && files_under(d.root("usb1") / "loras") == 0,
          "all on ext1, both sources empty");
}

// A move that fails or is cancelled leaves storage.txt byte for byte as it was.
void test_storage_file_kept() {
    for (const bool cancel : { false, true }) {
        Drives d(cancel ? "kept-cancel" : "kept-fail");
        Env    e(cancel ? "kept-cancel-env" : "kept-fail-env");
        write(d.root("ext1") / "models" / "a.gguf", bytes_of('a', 100));
        write(d.root("usb1") / "loras" / "l.safetensors", bytes_of('l', 50));
        write(d.root("usb1") / "loras" / "m.safetensors", bytes_of('m', 60));
        const StorageDrives now{ "ext1", "usb1" };
        check(write_storage_drives(d.storage(), now), "storage.txt before");
        const std::string before = read(d.storage());
        MovePlan          plan;
        std::string       error;
        check(plan_move("console", { "loras" }, now, plan, error, d.mnt(), d.console()), "planned: " + error);
        e.roots         = plan.roots;
        e.storage_file  = d.storage();
        e.storage_after = plan.after;
        ModelMover mover(e.hooks(), 0);
        e.put_hook = [&](int call, const std::string &, const std::string &, const std::atomic<bool> &,
                         const std::function<void(uint64_t)> &, std::string & err) -> std::optional<bool> {
            if (call != 2) {
                return std::nullopt;
            }
            if (cancel) {
                mover.cancel();
                err = "stopped";
            } else {
                err = "the drive is full";
            }
            return false;
        };
        check(e.run(mover, plan.from, "console"), "runs");
        const MoveState s = mover.state();
        check(s.state == (cancel ? "cancelled" : "failed") && e.commits == 0, "ended without a commit: " + move_state_json(s));
        check(read(d.storage()) == before && before == "ext1\nusb1\n", "storage.txt as it was");
        check(files_under(d.root("usb1") / "loras") == 2 && files_under(d.root("ext1") / "models") == 1, "the sources are whole");
        check(!fs::exists(d.root("console") / "models"), "nothing of the models was touched");
    }
}

// One kind's drive is gone (its folder is not there): the other kind is copied, and both are on the new drive.
void test_one_source_gone() {
    Drives d("one-gone");
    Env    e("one-gone-env");
    write(d.root("ext1") / "models" / "a.gguf", bytes_of('a', 100));
    // the LoRAs were on usb1, which is unplugged: /mnt/usb1 is an empty mount point
    const StorageDrives now{ "ext1", "usb1" };
    check(write_storage_drives(d.storage(), now), "storage.txt before");
    MovePlan    plan;
    std::string error;
    check(plan_move("console", {}, now, plan, error, d.mnt(), d.console()), "planned: " + error);
    e.roots         = plan.roots;
    e.storage_file  = d.storage();
    e.storage_after = plan.after;
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover, plan.from, "console"), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.files_total == 1 && s.files_done == 1 && s.warning.empty(), "done with the one file: " + move_state_json(s));
    check(read(d.storage()) == "console\n" && read(d.root("console") / "models" / "a.gguf") == bytes_of('a', 100) &&
              fs::is_directory(d.root("console") / "loras"),
          "both on the console, the LoRAs' folder made");
    check(!fs::exists(d.root("usb1")), "nothing written to the drive that is gone");
}

// plan_copy: a backup of the kinds to a drive; the presets are on the console.
void test_plan_copy() {
    MovePlan            p;
    std::string         error;
    const StorageDrives both_console{ "console", "console" };
    check(plan_copy("usb1", {}, both_console, p, error) &&
              p.what == std::vector<std::string>({ "models", "loras", "presets" }) && p.from == "console" &&
              p.roots.mode == "copy",
          "no what: all three: " + error);
    check(p.roots.from == std::vector<std::string>({ "/data/PS5SD/models", "/data/PS5SD/loras", "/data/PS5SD/presets" }) &&
              p.roots.to == std::vector<std::string>({ "/mnt/usb1/PS5SD/models", "/mnt/usb1/PS5SD/loras",
                                                       "/mnt/usb1/PS5SD/presets" }) &&
              p.roots.to_ids == std::vector<std::string>({ "usb1", "usb1", "usb1" }) && p.roots.to_drive_path == "/mnt/usb1",
          "the folders a move would use");
    check(p.after.models == "console" && p.after.loras == "console", "a copy switches nothing");
    check(plan_copy("usb1", { "presets", "loras" }, both_console, p, error) &&
              p.what == std::vector<std::string>({ "loras", "presets" }),
          "LoRAs and presets, in their order");

    const StorageDrives apart{ "ext1", "usb1" };
    check(plan_copy("usb1", {}, apart, p, error) && p.what == std::vector<std::string>({ "models", "presets" }) &&
              p.from == "ext1" && p.roots.from[0] == "/mnt/ext1/PS5SD/models" && p.roots.from[1] == "/data/PS5SD/presets",
          "the LoRAs live on usb1: left out");
    check(plan_copy("console", {}, apart, p, error) && p.what == std::vector<std::string>({ "models", "loras" }) &&
              p.roots.to == std::vector<std::string>({ "/data/PS5SD/models", "/data/PS5SD/loras" }) &&
              p.roots.to_drive_path == "/data",
          "to the console: the presets are there already");

    check(!plan_copy("console", { "presets" }, both_console, p, error) && error == "the presets are on console already",
          "presets to the console: " + error);
    check(!plan_copy("usb1", { "loras" }, apart, p, error) && error == "the LoRAs are on usb1 already", "LoRAs there: " + error);
    check(!plan_copy("usb1", { "gallery" }, both_console, p, error) && error.find("\"presets\"") != std::string::npos,
          "a kind that is none: " + error);
    check(!plan_copy("usb9", {}, both_console, p, error) && error.rfind("no such drive", 0) == 0, "a drive that is none");
    check(p.what.empty() && p.roots.from.empty(), "a refused plan is empty");
}

// plan_restore: a copy on a drive back into the folders where the kinds are now.
void test_plan_restore() {
    Drives      d("plan-restore");
    MovePlan    p;
    std::string error;
    write(d.root("usb1") / "loras" / "l.safetensors", bytes_of('l', 10));
    write(d.root("usb1") / "presets" / "my.txt", bytes_of('p', 10));
    fs::create_directories(d.root("usb1") / "models" / "diffusion_models");  // a folder, but no file
    write(d.root("usb1") / "models" / "vae" / "v.safetensors.part", bytes_of('v', 10));  // and a .part
    const StorageDrives both_console{ "console", "console" };

    check(plan_restore("usb1", {}, both_console, p, error, d.mnt(), d.console()) &&
              p.what == std::vector<std::string>({ "loras", "presets" }) && p.from == "usb1" && p.roots.mode == "restore",
          "no what: the kinds with a copy: " + error);
    check(p.roots.from == std::vector<std::string>({ (d.root("usb1") / "loras").string(), (d.root("usb1") / "presets").string() }) &&
              p.roots.to == std::vector<std::string>({ (d.root("console") / "loras").string(), (d.root("console") / "presets").string() }) &&
              p.roots.to_ids == std::vector<std::string>({ "console", "console" }) &&
              p.roots.to_paths == std::vector<std::string>({ d.console(), d.console() }) && p.roots.to_drive_path == d.console(),
          "into the console's folders");

    // the models are on ext1: their copy goes there
    write(d.root("usb1") / "models" / "a.gguf", bytes_of('a', 10));
    const StorageDrives models_ext1{ "ext1", "console" };
    check(plan_restore("usb1", { "models", "presets" }, models_ext1, p, error, d.mnt(), d.console()) &&
              p.what == std::vector<std::string>({ "models", "presets" }) &&
              p.roots.to == std::vector<std::string>({ (d.root("ext1") / "models").string(), (d.root("console") / "presets").string() }) &&
              p.roots.to_ids == std::vector<std::string>({ "ext1", "console" }),
          "each kind to its own drive: " + error);

    // the LoRAs live on usb1: that is no copy
    const StorageDrives loras_usb1{ "console", "usb1" };
    check(plan_restore("usb1", {}, loras_usb1, p, error, d.mnt(), d.console()) &&
              p.what == std::vector<std::string>({ "models", "presets" }),
          "the live LoRAs are left out");
    check(!plan_restore("usb1", { "loras" }, loras_usb1, p, error, d.mnt(), d.console()) &&
              error == "the LoRAs are on usb1 itself; there is no copy of them to load",
          "only the live ones: " + error);

    // asked for a kind that has no copy
    fs::remove_all(d.root("usb1") / "models");
    check(!plan_restore("usb1", { "models", "loras" }, both_console, p, error, d.mnt(), d.console()) &&
              error == "usb1 has no copy of the models",
          "no copy of the models: " + error);
    check(!plan_restore("ext1", {}, both_console, p, error, d.mnt(), d.console()) &&
              error == "ext1 has no copy of the models, LoRAs and presets to load",
          "nothing there: " + error);
    check(!plan_restore("usb1", { "embeddings" }, both_console, p, error, d.mnt(), d.console()) &&
              error.find("\"presets\"") != std::string::npos,
          "a kind that is none: " + error);
    check(!plan_restore("/mnt/usb1", {}, both_console, p, error, d.mnt(), d.console()), "a drive that is none");
}

// A copy (a backup): the files land in the drive's folders, the sources and storage.txt stay as they
// were, the model is not unloaded, there is no commit, and no .part is taken.
void test_copy() {
    Drives d("copy");
    Env    e("copy-env");
    write(d.root("console") / "models" / "diffusion_models" / "a.gguf", bytes_of('a', 1000));
    write(d.root("console") / "loras" / "l.safetensors", bytes_of('l', 500));
    write(d.root("console") / "loras" / "l.json", bytes_of('j', 20));
    write(d.root("console") / "loras" / "dl.safetensors.part", bytes_of('d', 70));  // a download that runs
    write(d.root("console") / "presets" / "mine.txt", "model=diffusion_models/a.gguf\n");
    check(write_storage_drives(d.storage(), StorageDrives{ "console", "console" }), "storage.txt before");
    const auto console_before = tree_of(d.root("console"));  // storage.txt is in it
    const std::string storage_before = read(d.storage());

    MovePlan    plan;
    std::string error;
    check(plan_copy("usb1", { "loras", "presets" }, read_storage_drives(d.storage()), plan, error, d.mnt(), d.console()),
          "planned: " + error);
    e.roots = plan.roots;
    ModelMover mover(e.hooks());  // as the app: a small file is copied again, even with the same size
    check(e.run(mover, plan.from, "usb1"), "runs");
    MoveState s = mover.state();
    check(s.state == "done" && s.mode == "copy" && s.what == std::vector<std::string>({ "loras", "presets" }) &&
              s.files_total == 3 && s.files_done == 3 &&
              s.bytes_total == 520 + std::string("model=diffusion_models/a.gguf\n").size(),
          "done, three files: " + move_state_json(s));
    check(e.enter == 0 && e.leave == 0 && e.commits == 0, "no standby, no commit");
    check(tree_of(d.root("console")) == console_before && read(d.storage()) == storage_before,
          "the console and storage.txt as they were");
    check(read(d.root("usb1") / "loras" / "l.safetensors") == bytes_of('l', 500) &&
              read(d.root("usb1") / "loras" / "l.json") == bytes_of('j', 20) &&
              read(d.root("usb1") / "presets" / "mine.txt") == "model=diffusion_models/a.gguf\n",
          "the LoRAs, their info and the preset are on the drive");
    check(!fs::exists(d.root("usb1") / "loras" / "dl.safetensors.part") && !fs::exists(d.root("usb1") / "models"),
          "no .part, no models");
    check(phases_in_order(e.states, { "preparing", "copying", "done" }), "the phases");
    bool deleting = false;
    for (const MoveState & st : e.states) {
        deleting = deleting || st.state == "deleting";
    }
    check(!deleting, "a copy deletes nothing");
    check(kinds_with_files(d.root("usb1").string()) == std::vector<std::string>({ "loras", "presets" }), "the drive has them");

    // again, after a change: the changed preset is copied again, one deleted on the console stays in the copy
    write(d.root("console") / "presets" / "mine.txt", "model=diffusion_models/b.gguf\n");
    fs::remove(d.root("console") / "loras" / "l.json");
    check(plan_copy("usb1", { "loras", "presets" }, read_storage_drives(d.storage()), plan, error, d.mnt(), d.console()),
          "planned again");
    e.roots = plan.roots;
    check(e.run(mover, plan.from, "usb1") && mover.state().state == "done", "runs again");
    check(read(d.root("usb1") / "presets" / "mine.txt") == "model=diffusion_models/b.gguf\n" &&
              fs::exists(d.root("usb1") / "loras" / "l.json"),
          "the copy is new, the deleted file stays in it");
}

// A copy whose file goes away meanwhile (a preset deleted) skips it; a load back whose drive goes away fails.
void test_copy_source_gone() {
    Drives d("copy-gone");
    Env    e("copy-gone-env");
    write(d.root("console") / "presets" / "a.txt", "a");
    write(d.root("console") / "presets" / "b.txt", "bb");
    MovePlan    plan;
    std::string error;
    check(plan_copy("usb1", { "presets" }, StorageDrives{}, plan, error, d.mnt(), d.console()), "planned: " + error);
    e.roots    = plan.roots;
    e.put_hook = [&](int call, const std::string &, const std::string &, const std::atomic<bool> &,
                     const std::function<void(uint64_t)> &, std::string &) -> std::optional<bool> {
        if (call == 1) {
            fs::remove(d.root("console") / "presets" / "b.txt");
        }
        return std::nullopt;
    };
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover, plan.from, "usb1"), "runs");
    MoveState s = mover.state();
    check(s.state == "done" && s.files_done == 2 && s.bytes_total == 1 && fs::exists(d.root("usb1") / "presets" / "a.txt") &&
              !fs::exists(d.root("usb1") / "presets" / "b.txt"),
          "the one that went is skipped: " + move_state_json(s));

    // a load back from a drive that is pulled: the files vanish with their folder
    Drives d2("restore-gone");
    Env    e2("restore-gone-env");
    write(d2.root("usb1") / "loras" / "a.safetensors", "a");
    write(d2.root("usb1") / "loras" / "b.safetensors", "bb");
    check(plan_restore("usb1", { "loras" }, StorageDrives{}, plan, error, d2.mnt(), d2.console()), "planned: " + error);
    e2.roots    = plan.roots;
    e2.put_hook = [&](int call, const std::string &, const std::string &, const std::atomic<bool> &,
                      const std::function<void(uint64_t)> &, std::string &) -> std::optional<bool> {
        if (call == 1) {
            fs::remove_all(d2.root("usb1"));
        }
        return std::nullopt;
    };
    ModelMover m2(e2.hooks(), 0);
    check(e2.run(m2, plan.from, plan.roots.to_ids[0]), "runs");
    s = m2.state();
    check(s.state == "failed" && s.error.find("is gone from") != std::string::npos, "the load fails: " + move_state_json(s));
}

// A load back never overwrites: a file that is there stays as it is, whatever its size; the missing ones come.
void test_restore() {
    Drives d("restore");
    Env    e("restore-env");
    // the copy on the stick
    write(d.root("usb1") / "loras" / "l.safetensors", bytes_of('l', 500));
    write(d.root("usb1") / "loras" / "l.json", "old info");
    write(d.root("usb1") / "loras" / "gone.safetensors", bytes_of('g', 300));
    write(d.root("usb1") / "loras" / "half.safetensors.part", bytes_of('h', 30));
    write(d.root("usb1") / "presets" / "mine.txt", "steps=4\n");
    write(d.root("usb1") / "presets" / "lost.txt", "steps=8\n");
    write(d.root("usb1") / "models" / "a.gguf", bytes_of('a', 1000));
    const auto stick_before = tree_of(d.root("usb1"));
    // the console now: some of it there, newer
    write(d.root("console") / "loras" / "l.safetensors", bytes_of('L', 500));
    write(d.root("console") / "loras" / "l.json", "newer info, longer");
    write(d.root("console") / "presets" / "mine.txt", "steps=6\n");
    check(write_storage_drives(d.storage(), StorageDrives{ "console", "console" }), "storage.txt before");
    const std::string storage_before = read(d.storage());

    MovePlan    plan;
    std::string error;
    check(plan_restore("usb1", { "loras", "presets" }, read_storage_drives(d.storage()), plan, error, d.mnt(), d.console()),
          "planned: " + error);
    e.roots = plan.roots;
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover, plan.from, plan.roots.to_ids[0]), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.mode == "restore" && s.from == "usb1" && s.to == "console" && s.files_total == 5 &&
              s.files_done == 5 && s.skipped == 3 && s.bytes_total == 300 + 8,
          "done, two loaded, three there already: " + move_state_json(s));
    check(read(d.root("console") / "loras" / "l.safetensors") == bytes_of('L', 500) &&
              read(d.root("console") / "loras" / "l.json") == "newer info, longer" &&
              read(d.root("console") / "presets" / "mine.txt") == "steps=6\n",
          "nothing that was there is overwritten (same size or not)");
    check(read(d.root("console") / "loras" / "gone.safetensors") == bytes_of('g', 300) &&
              read(d.root("console") / "presets" / "lost.txt") == "steps=8\n",
          "the missing ones are back");
    check(!fs::exists(d.root("console") / "loras" / "half.safetensors.part") && !fs::exists(d.root("console") / "models"),
          "no .part, and the models were not asked for");
    check(tree_of(d.root("usb1")) == stick_before && read(d.storage()) == storage_before, "the stick and storage.txt as they were");
    check(e.enter == 0 && e.leave == 0 && e.commits == 0, "no standby, no commit");
}

// A file that turns up during a load back (a preset saved meanwhile) is not overwritten either.
void test_restore_late() {
    Drives d("restore-late");
    Env    e("restore-late-env");
    write(d.root("usb1") / "loras" / "l.safetensors", bytes_of('l', 500));
    write(d.root("usb1") / "presets" / "new.txt", "steps=8\n");
    fs::create_directories(d.root("console") / "presets");
    MovePlan    plan;
    std::string error;
    check(plan_restore("usb1", { "loras", "presets" }, StorageDrives{ "console", "console" }, plan, error, d.mnt(),
                       d.console()),
          "planned: " + error);
    e.roots    = plan.roots;
    const fs::path saved = d.root("console") / "presets" / "new.txt";
    e.put_hook = [&](int call, const std::string &, const std::string &, const std::atomic<bool> &,
                     const std::function<void(uint64_t)> &, std::string &) -> std::optional<bool> {
        if (call == 1) {
            write(saved, "steps=6, mine\n");  // saved while the LoRA is copied
        }
        return std::nullopt;
    };
    ModelMover mover(e.hooks(), 0);
    check(e.run(mover, plan.from, plan.roots.to_ids[0]), "runs");
    const MoveState s = mover.state();
    check(s.state == "done" && s.files_total == 2 && s.files_done == 2 && s.skipped == 1 && s.bytes_total == 500 &&
              e.puts == 1,
          "the LoRA loaded, the preset skipped: " + move_state_json(s));
    check(read(saved) == "steps=6, mine\n", "the preset saved meanwhile is kept");
    check(read(d.root("console") / "loras" / "l.safetensors") == bytes_of('l', 500), "the LoRA is back");
}

// The room for a load back is asked of each drive it writes to.
void test_restore_space() {
    Drives d("restore-space");
    Env    e("restore-space-env");
    write(d.root("usb1") / "models" / "a.gguf", bytes_of('a', 1000));
    write(d.root("usb1") / "presets" / "p.txt", bytes_of('p', 10));
    MovePlan    plan;
    std::string error;
    check(plan_restore("usb1", {}, StorageDrives{ "ext1", "console" }, plan, error, d.mnt(), d.console()), "planned: " + error);
    e.roots = plan.roots;
    std::vector<std::string> asked;
    MoveHooks                h = e.hooks();
    h.free_space               = [&](const std::string & path, uint64_t & out, std::string &) {
        asked.push_back(path);
        out = path == d.console() ? kSpaceMargin + 100 : kSpaceMargin + 10;  // ext1 is short of 990 bytes
        return true;
    };
    ModelMover  mover(h, 0);
    std::string start_error;
    check(mover.start("usb1", plan.roots.to_ids[0], plan.roots, start_error) && wait_idle(mover), "runs: " + start_error);
    const MoveState s = mover.state();
    check(s.state == "failed" && s.error.rfind("Not enough space on ext1: the load needs ", 0) == 0,
          "ext1 is too small: " + s.error);
    check(asked == std::vector<std::string>({ (fs::path(d.mnt()) / "ext1").string() }) || asked.size() == 1,
          "ext1 asked first, and the check stops there");
    check(!fs::exists(d.root("ext1") / "models") && !fs::exists(d.root("console") / "presets" / "p.txt"), "nothing copied");
}

}  // namespace

int main() {
    test_local_sink();
    test_state_json();
    test_refused_starts();
    test_plan();
    test_plan_copy();
    test_plan_restore();
    test_copy();
    test_copy_source_gone();
    test_restore();
    test_restore_late();
    test_restore_space();
    test_loras_only();
    test_storage_file_kept();
    test_one_source_gone();
    test_full_move();
    test_skip_and_overwrite();
    test_small_files_copied_again();
    test_same_size_other_bytes();
    test_space();
    test_failing_sink();
    test_vanishing_source();
    test_commit();
    test_fat32_hint();
    test_hooks_failing();
    test_delete_warning();
    test_cancel();
    if (failures == 0) {
        std::printf("test_model_move: ok\n");
    }
    return failures == 0 ? 0 : 1;
}
