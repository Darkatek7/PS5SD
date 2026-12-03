// Host test for storage.hpp, usb_copy.hpp and pwa.hpp: the space rule, drive
// ids, the drives for the models, mount detection, folder sizes, the copy (names, skip rule, parameters),
// the settings field and the manifest.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "model_move.hpp"  // compile check: both headers in one file
#include "models.hpp"
#include "pwa.hpp"
#include "storage.hpp"
#include "usb_copy.hpp"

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

constexpr uint64_t GB = 1000ull * 1000 * 1000;

void test_space() {
    check(space_shortfall(0, 0).empty(), "size not known: fits");
    check(space_shortfall(GB, 3 * GB).empty(), "fits");
    check(space_shortfall(GB, GB + kSpaceMargin).empty(), "exactly with the margin fits");
    check(!space_shortfall(GB, GB + kSpaceMargin - 1).empty(), "one byte short of the margin does not");
    check(space_shortfall(7300000000ull, 5100000000ull) ==
              "Not enough space on the console: it needs 7.3 GB, 5.1 GB are free.",
          "the text: " + space_shortfall(7300000000ull, 5100000000ull));
    check(space_shortfall(100, 0).find("0.0 GB are free") != std::string::npos, "no room at all");
    check(space_shortfall(7300000000ull, 5100000000ull, "/mnt/ext1/PS5SD/models/x.gguf")
              .rfind("Not enough space on ext1: it needs 7.3 GB", 0) == 0,
          "a file on extended storage names the drive");
    check(space_shortfall(7300000000ull, 5100000000ull, "/data/PS5SD/models/x.gguf").rfind("Not enough space on the console", 0) == 0,
          "a file under /data: the console");
}

void test_ids_and_mounts() {
    check(usb_id_ok("usb0") && usb_id_ok("usb7"), "usb0 and usb7");
    check(!usb_id_ok("usb8") && !usb_id_ok("usb") && !usb_id_ok("usb00") && !usb_id_ok("USB0") && !usb_id_ok("") &&
              !usb_id_ok("../usb0") && !usb_id_ok("usb0/"),
          "other ids");
    check(is_mount_point(6, 5), "another device");
    check(!is_mount_point(5, 5), "an empty mount point");

    const fs::path root = fs::temp_directory_path() / "ps5sd-test-mnt";
    fs::remove_all(root);
    for (int i = 0; i < 8; i++) {
        fs::create_directories(root / ("usb" + std::to_string(i)));
    }
    check(usb_drives(root.string()).empty(), "empty mount points are no drives");
    check(!usb_mounted(root.string(), "usb9") && !usb_mounted((root / "none").string(), "usb0"), "no such drive");
    fs::remove_all(root);
}

void test_sizes_and_json() {
    const fs::path dir = fs::temp_directory_path() / "ps5sd-test-size";
    fs::remove_all(dir);
    write(dir / "a.png", std::string(100, 'a'));
    write(dir / ".thumbs" / "a.png.jpg", std::string(20, 'b'));
    check(dir_bytes(dir.string()) == 120, "hidden folders count");
    check(dir_bytes((dir / "nope").string()) == 0, "no folder: 0");

    SizeCache cache(30);
    const auto t0 = std::chrono::steady_clock::now();
    int        calls = 0;
    auto       f     = [&] { return static_cast<uint64_t>(++calls); };
    check(cache.get("k", t0, f) == 1 && cache.get("k", t0 + std::chrono::seconds(29), f) == 1 && calls == 1,
          "kept for 30 s");
    check(cache.get("k", t0 + std::chrono::seconds(31), f) == 2, "computed again after 30 s");
    check(cache.get("other", t0, f) == 3, "keys apart");

    StorageInfo s;
    s.console_free  = 4;
    s.models        = 1;
    s.gallery       = 3;
    s.usb.push_back({ "usb0", "/mnt/usb0", 50 });
    s.usb.push_back({ "usb1", "/mnt/usb1", -1 });
    const auto j = nlohmann::json::parse(storage_json(s));
    check(j["console"]["path"] == "/data" && j["console"]["free"] == 4 && !j["console"].contains("total"), "console");
    check(j["used"]["models"] == 1 && j["used"]["loras"] == 0 && j["used"]["gallery"] == 3 && j["used"]["upscalers"] == 0,
          "used");
    check(j["usb"].size() == 2 && j["usb"][0]["id"] == "usb0" && j["usb"][0]["path"] == "/mnt/usb0" &&
              j["usb"][0]["free"] == 50 && j["usb"][1]["free"].is_null(),
          "usb; a free space not known is null");
    check(nlohmann::json::parse(storage_json(StorageInfo{}))["console"]["free"].is_null(), "console free not known: null");
    check(j["used"]["presets"] == 0, "used: presets");
    s.presets = 48000;
    check(nlohmann::json::parse(storage_json(s))["used"]["presets"] == 48000, "used: the presets' bytes");

    // which kinds a drive's PS5SD folder holds (a copy to load back)
    const fs::path root = dir / "PS5SD";
    check(!folder_has_files((root / "models").string()) && kinds_with_files(root.string()).empty(), "no folder: none");
    fs::create_directories(root / "models" / "diffusion_models" / "deeper");
    write(root / "models" / "vae" / "v.safetensors.part", "half");
    check(!folder_has_files((root / "models").string()), "empty folders and a .part are no file");
    write(root / "loras" / "sub" / "l.safetensors", "l");
    write(root / "presets" / ".hidden.txt", "p");
    check(kinds_with_files(root.string()) == std::vector<std::string>({ "loras", "presets" }), "a file below, a hidden one");
    write(root / "models" / "diffusion_models" / "deeper" / "a.gguf", "a");
    check(kinds_with_files(root.string()) == std::vector<std::string>({ "models", "loras", "presets" }), "all three");
    check(kinds_with_files("").empty(), "no root: none");
    fs::remove_all(dir);
}

void test_request() {
    std::string              to, error;
    std::vector<std::string> names;
    check(parse_copy_request(R"({"to": "usb1"})", to, names, error) && to == "usb1" && names.empty(), "the whole gallery");
    check(parse_copy_request(R"({"to": "usb1", "names": []})", to, names, error) && names.empty(), "empty list: all");
    check(parse_copy_request(R"({"to": "usb2", "names": ["sd_1.png", "sd_2.webm", "sd_1.png"]})", to, names, error) &&
              names.size() == 2,
          "names, once each");
    check(!parse_copy_request(R"({"to": "usb8"})", to, names, error), "usb8");
    check(!parse_copy_request(R"({"to": "/mnt/usb0"})", to, names, error), "a path");
    check(!parse_copy_request(R"({"names": []})", to, names, error), "no drive");
    check(!parse_copy_request("[]", to, names, error) && !parse_copy_request("", to, names, error), "not an object");
    for (const char * bad : { "../sd_1.png", "a/b.png", "a\\\\b.png", "..", ".hidden.png", "sd_1.txt", "tmp_sd_1.png", "sd_1.png\\u0000" }) {
        const std::string body = std::string(R"({"to": "usb0", "names": [")") + bad + "\"]}";
        check(!parse_copy_request(body, to, names, error), std::string("refused: ") + bad);
    }
    check(!parse_copy_request(R"({"to": "usb0", "names": [1]})", to, names, error), "a number as a name");
    check(!parse_copy_request(R"({"to": "usb0", "names": "sd_1.png"})", to, names, error), "names not a list");
    check(copy_is_there(5, true, 5) && !copy_is_there(5, true, 4) && !copy_is_there(5, false, 0), "skip rule");
}

void test_copy() {
    const fs::path base = fs::temp_directory_path() / "ps5sd-test-copy";
    fs::remove_all(base);
    const fs::path out = base / "outputs", root = base / "mnt";
    write(out / "sd_1.png", "one");
    write(out / "sd_2.webm", "video!");
    write(out / ".thumbs" / "sd_2.webm.txt", "prompt");
    write(out / "sd_3.png", "three");
    write(out / "tmp_sd_4.png", "temporary");
    write(out / ".thumbs" / "sd_1.png.jpg", "thumb");
    fs::create_directories(root / "usb0");

    check(gallery_files(out.string()) == (std::vector<std::string>{ "sd_1.png", "sd_2.webm", "sd_3.png" }),
          "the gallery lists no tmp_ and no hidden files");

    std::atomic<bool> stop{ false };
    LocalSink         sink;
    uint64_t          bytes = 0;
    std::string       error;
    const std::string dest = (root / "usb0" / "PS5SD").string();
    check(copy_gallery_file(sink, out.string(), dest, "sd_1.png", stop, bytes, error) == CopyResult::Copied &&
              read(dest + "/sd_1.png") == "one" && bytes == 3,
          "copied: " + error);
    check(!fs::exists(dest + "/.thumbs"), "no parameters, no .thumbs");
    check(copy_gallery_file(sink, out.string(), dest, "sd_1.png", stop, bytes, error) == CopyResult::Skipped && bytes == 3,
          "same size: skipped");
    write(dest + "/sd_1.png", "x");
    check(copy_gallery_file(sink, out.string(), dest, "sd_1.png", stop, bytes, error) == CopyResult::Copied &&
              read(dest + "/sd_1.png") == "one",
          "another size: copied again");
    check(copy_gallery_file(sink, out.string(), dest, "sd_2.webm", stop, bytes, error) == CopyResult::Copied &&
              read(dest + "/sd_2.webm") == "video!" && read(dest + "/.thumbs/sd_2.webm.txt") == "prompt",
          "the parameters go along");
    check(!fs::exists(dest + "/sd_2.webm.part"), "no .part left");
    check(copy_gallery_file(sink, out.string(), dest, "sd_9.png", stop, bytes, error) == CopyResult::Missing, "a file that is gone");
    stop = true;
    write(dest + "/sd_3.png", "x");
    check(copy_gallery_file(sink, out.string(), dest, "sd_3.png", stop, bytes, error) == CopyResult::Failed &&
              error == "stopped",
          "stop");

    // the worker: a manual copy of everything, then a background one
    auto only_usb0 = [](const std::string & id) { return id == "usb0"; };
    GalleryCopier copier(out.string(), root.string(), [](std::string &) { return std::make_unique<LocalSink>(); }, only_usb0);
    check(nlohmann::json::parse(copier.status_json())["state"] == "idle", "idle at first");
    bool busy = false;
    check(copier.start("usb0", {}, busy), "started");
    auto wait_for = [&](const char * state) {
        for (int i = 0; i < 500; i++) {
            if (nlohmann::json::parse(copier.status_json())["state"] == state) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    check(wait_for("done"), "done: " + copier.status_json());
    auto st = nlohmann::json::parse(copier.status_json());
    check(st["to"] == "usb0" && st["total"] == 3 && st["done"] == 3 && st["error"] == "", "counts: " + copier.status_json());
    check(st["skipped"] == 2 && st["bytes"] == 5, "sd_1.png and sd_2.webm were there: " + copier.status_json());
    check(read(dest + "/sd_3.png") == "three" && !fs::exists(dest + "/tmp_sd_4.png"), "gallery copied, tmp_ not");

    write(out / "sd_5.png", "five");
    copier.enqueue("usb0", "sd_5.png");
    for (int i = 0; i < 500 && !fs::exists(dest + "/sd_5.png"); i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(read(dest + "/sd_5.png") == "five", "a background copy");
    copier.enqueue("usb3", "sd_5.png");  // an empty mount point: skipped with a log line
    copier.stop_and_join();
    check(!copier.start("usb0", {}, busy), "no start once stopped");

    // a drive that is not there: failed
    GalleryCopier c2(out.string(), (base / "nothing").string(), [](std::string &) { return std::make_unique<LocalSink>(); },
                    [](const std::string &) { return false; });
    check(c2.start("usb0", { "sd_1.png" }, busy), "started (2)");
    for (int i = 0; i < 500 && nlohmann::json::parse(c2.status_json())["state"] == "copying"; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    st = nlohmann::json::parse(c2.status_json());
    check(st["state"] == "failed" && !st["error"].get<std::string>().empty(), "failed: " + c2.status_json());
    c2.stop_and_join();
    fs::remove_all(base);
}

void test_model_drives() {
    check(storage_drive_ok("console") && storage_drive_ok("ext0") && storage_drive_ok("ext1") && storage_drive_ok("usb0") &&
              storage_drive_ok("usb7"),
          "drive ids");
    for (const char * bad : { "", "ext2", "ext", "usb8", "USB0", "Console", "/mnt/ext1", "../ext1", "ext1/", "original_m2", "console " }) {
        check(!storage_drive_ok(bad), std::string("not a drive: ") + bad);
    }
    check(drive_root("console") == "/data/PS5SD" && drive_root("ext1") == "/mnt/ext1/PS5SD" &&
              drive_root("usb3") == "/mnt/usb3/PS5SD" && drive_root("ext0", "/m", "/d") == "/m/ext0/PS5SD" &&
              drive_root("console", "/m", "/d") == "/d/PS5SD",
          "drive roots");
    check(drive_root("../x").empty() && drive_root("").empty(), "no root for a bad id");

    const fs::path mnt = fs::temp_directory_path() / "ps5sd-test-drives";
    fs::remove_all(mnt);
    for (const char * id : { "ext0", "ext1", "usb0", "usb1", "original_m2" }) {
        fs::create_directories(mnt / id);
    }
    check(drive_there(mnt.string(), "console"), "the console is always there");
    check(!drive_there(mnt.string(), "ext0") && !drive_there(mnt.string(), "ext1") && !drive_there(mnt.string(), "usb0"),
          "empty mount points are no drives");
    check(!drive_there(mnt.string(), "original_m2") && !drive_there(mnt.string(), "nope") && !drive_there((mnt / "x").string(), "ext1"),
          "other names, no /mnt");
    const auto drives = storage_drives(mnt.string(), "/data");
    check(drives.size() == 1 && drives[0].id == "console" && drives[0].kind == "console" && drives[0].path == "/data" &&
              drives[0].free_bytes == -1,
          "only the console when nothing is mounted");
    // /proc lies on another device than /: a mounted file system for dir_is_mounted
    if (fs::is_directory("/proc") && fs::is_directory("/")) {
        check(dir_is_mounted("/proc", "/"), "/proc is a mount");
        check(!dir_is_mounted("/proc", "/proc") && !dir_is_mounted("/nowhere", "/"), "same device, no folder");
    }
    fs::remove_all(mnt);

    const fs::path dir  = fs::temp_directory_path() / "ps5sd-test-models-drive";
    const std::string f = (dir / "storage.txt").string();
    fs::remove_all(dir);
    check(read_models_drive(f) == "console", "no file: console");
    check(write_models_drive(f, "ext1") && read_models_drive(f) == "ext1" && read(f) == "ext1\n", "written");
    check(!fs::exists(f + ".tmp"), "no temporary file left");
    check(write_models_drive(f, "usb2") && read_models_drive(f) == "usb2", "written again");
    check(!write_models_drive(f, "/mnt/ext1") && !write_models_drive(f, "") && read_models_drive(f) == "usb2",
          "a bad id leaves the file as it is");
    write(f, "  ext0 \r\n");
    check(read_models_drive(f) == "ext0", "blanks and CRLF are cut");
    write(f, "ext1\nsecond line\n");
    check(read_models_drive(f) == "ext1", "the first line");
    for (const char * bad : { "", "\n", "ext7\n", "hello", "../ext1", "EXT1" }) {
        write(f, bad);
        check(read_models_drive(f) == "console", std::string("not an id: ") + bad);
    }
    // the LoRAs' drive: the second line
    fs::remove(f);
    check(read_storage_drives(f).models == "console" && read_storage_drives(f).loras == "console", "no file: both on the console");
    write(f, "ext1\n");
    check(read_storage_drives(f).models == "ext1" && read_storage_drives(f).loras == "ext1", "one line: both on that drive");
    write(f, "ext1\r\n usb2 \r\n");
    check(read_storage_drives(f).models == "ext1" && read_storage_drives(f).loras == "usb2", "two lines, blanks and CRLF cut");
    check(read_models_drive(f) == "ext1", "an older build reads the models' drive from it");
    write(f, "ext1\nsecond line\n");
    check(read_storage_drives(f).loras == "ext1", "a second line that is no drive: as the models");
    write(f, "nonsense\nusb1\n");
    check(read_storage_drives(f).models == "console" && read_storage_drives(f).loras == "usb1", "each line by itself");
    check(write_storage_drives(f, { "ext1", "usb3" }) && read(f) == "ext1\nusb3\n", "two drives: two lines");
    check(read_storage_drives(f).models == "ext1" && read_storage_drives(f).loras == "usb3", "and read again");
    check(!fs::exists(f + ".tmp"), "no temporary file left after two lines");
    check(write_storage_drives(f, { "console", "console" }) && read(f) == "console\n", "the same drive: one line");
    check(write_storage_drives(f, { "console", "ext1" }) && !write_storage_drives(f, { "console", "ext9" }) &&
              !write_storage_drives(f, { "", "ext1" }) && read(f) == "console\next1\n",
          "a bad id leaves the file as it is");
    fs::remove_all(dir);

    // the answer of GET storage
    StorageInfo s;
    auto        j = nlohmann::json::parse(storage_json(s));
    check(j["models_on"]["drive"] == "console" && j["models_on"]["path"] == "/data/PS5SD" && j["models_on"]["there"] == true &&
              j["drives"].is_array() && j["drives"].empty(),
          "defaults: " + storage_json(s));
    s.models_drive = "ext1";
    s.models_path  = "/mnt/ext1/PS5SD";
    s.models_there = false;
    s.drives.push_back({ "console", "console", "/data", 7 });
    s.drives.push_back({ "ext1", "extended", "/mnt/ext1", -1 });
    s.drives.push_back({ "usb0", "usb", "/mnt/usb0", 0, { "loras", "presets" } });
    j = nlohmann::json::parse(storage_json(s));
    check(j["drives"][0]["has"].is_array() && j["drives"][0]["has"].empty() &&
              j["drives"][2]["has"] == nlohmann::json::array({ "loras", "presets" }),
          "drives: has");
    check(j["models_on"] == nlohmann::json({ { "drive", "ext1" }, { "path", "/mnt/ext1/PS5SD" }, { "there", false } }),
          "models_on");
    check(j["loras_on"] == nlohmann::json({ { "drive", "console" }, { "path", "/data/PS5SD" }, { "there", true } }),
          "loras_on: its own drive");
    s.loras_drive = "usb0";
    s.loras_path  = "/mnt/usb0/PS5SD";
    s.loras_there = false;
    check(nlohmann::json::parse(storage_json(s))["loras_on"] ==
              nlohmann::json({ { "drive", "usb0" }, { "path", "/mnt/usb0/PS5SD" }, { "there", false } }),
          "loras_on on another drive");
    check(j["drives"].size() == 3 && j["drives"][0]["id"] == "console" && j["drives"][0]["kind"] == "console" &&
              j["drives"][0]["path"] == "/data" && j["drives"][0]["free"] == 7 && j["drives"][1]["kind"] == "extended" &&
              j["drives"][1]["free"].is_null() && j["drives"][2]["kind"] == "usb" && j["drives"][2]["free"] == 0,
          "drives; free not known is null");
    check(j["console"]["path"] == "/data" && j["used"]["models"] == 0 && j["usb"].is_array(), "the old fields stay");
}

void test_settings_and_manifest() {
    AppSettings s;
    std::string error;
    check(s.usb_copy.empty() && nlohmann::json::parse(settings_json(s))["usb_copy"] == "", "off by default");
    check(apply_settings(R"({"usb_copy": "usb2"})", s, error) && s.usb_copy == "usb2", "set");
    check(nlohmann::json::parse(settings_json(s))["usb_copy"] == "usb2", "in the json");
    check(apply_settings(R"({"tv_images": false})", s, error) && s.usb_copy == "usb2", "kept");
    check(!apply_settings(R"({"usb_copy": "usb9"})", s, error) && s.usb_copy == "usb2", "usb9 refused: " + error);
    check(!apply_settings(R"({"usb_copy": true})", s, error) && !apply_settings(R"({"usb_copy": "/mnt/usb0"})", s, error),
          "wrong type, a path");
    check(apply_settings(R"({"usb_copy": ""})", s, error) && s.usb_copy.empty(), "off");
    s.usb_copy = "usb1";
    check(apply_settings(R"({"usb_copy": null})", s, error) && s.usb_copy.empty(), "null is off");

    std::string png("\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\x02\0\0\0\x02\0\x08\x06", 26);
    uint32_t    w = 0, h = 0;
    check(png_dimensions(png, w, h) && w == 512 && h == 512, "PNG size");
    check(!png_dimensions("not a png at all, really not", w, h) && !png_dimensions("", w, h), "not a PNG");
    const auto m = nlohmann::json::parse(manifest_json("512x512"));
    check(m["name"] == "PS5SD" && m["short_name"] == "PS5SD" && m["start_url"] == "/" && m["display"] == "standalone" &&
              m["background_color"] == "#f2f2f7" && m["theme_color"] == "#007aff",
          "manifest fields");
    check(m["icons"].size() == 1 && m["icons"][0]["src"] == "/ps5sd/v1/app/icon.png" &&
              m["icons"][0]["sizes"] == "512x512" && m["icons"][0]["type"] == "image/png",
          "manifest icon");
    check(!nlohmann::json::parse(manifest_json(""))["icons"][0].contains("sizes"), "no size when not known");
}

}  // namespace

int main() {
    test_space();
    test_ids_and_mounts();
    test_sizes_and_json();
    test_model_drives();
    test_request();
    test_copy();
    test_settings_and_manifest();
    if (failures == 0) {
        std::printf("test_storage: ok\n");
    }
    return failures == 0 ? 0 : 1;
}
