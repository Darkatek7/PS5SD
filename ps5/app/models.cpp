// SPDX-License-Identifier: GPL-3.0-or-later
#include "models.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>

#include "json.hpp"
#include "lora_info.hpp"
#include "net_family.hpp"
#include "storage.hpp"

namespace fs = std::filesystem;

namespace ps5sd {
namespace {

// Only the error_code overloads: on the console stat("") fails with EINVAL,
// which the throwing ones turn into an exception.
bool is_file(const fs::path & p) {
    std::error_code ec;
    return !p.empty() && fs::is_regular_file(p, ec) && !ec;
}

uint64_t size_of(const fs::path & p) {
    std::error_code ec;
    const auto n = fs::file_size(p, ec);
    return ec ? 0 : static_cast<uint64_t>(n);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool is_checkpoint_name(const std::string & name) {
    const std::string n = lower(name);
    for (const char * ext : { ".gguf", ".safetensors", ".ckpt", ".sft" }) {
        const std::string e = ext;
        if (n.size() > e.size() && n.compare(n.size() - e.size(), e.size(), e) == 0) {
            return true;
        }
    }
    return false;
}

// A safe id: a file or preset name, never a path.
bool is_plain_name(const std::string & id) {
    return !id.empty() && id.find('/') == std::string::npos && id.find('\\') == std::string::npos && id != "." &&
           id != ".." && id.find("..") == std::string::npos;
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.pop_back();
    }
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

// "steps=25 cfg=6" -> {{"steps","25"},{"cfg","6"}}
std::vector<std::pair<std::string, std::string>> parse_defaults(const std::string & text) {
    std::vector<std::pair<std::string, std::string>> out;
    std::istringstream in(text);
    for (std::string word; in >> word;) {
        const size_t eq = word.find('=');
        if (eq != std::string::npos && eq > 0) {
            out.emplace_back(word.substr(0, eq), word.substr(eq + 1));
        }
    }
    return out;
}

void add_files(ModelEntry & e) {
    for (size_t i = 0; i + 1 < e.args.size(); i++) {
        if (is_model_path_option(e.args[i])) {
            const std::string & f = e.args[i + 1];
            e.files.push_back(f);
            if (is_file(fs::u8path(f))) {
                e.bytes += size_of(fs::u8path(f));
            } else {
                e.missing.push_back(f);
            }
        }
    }
}

// The ControlNet a preset loads (--control-net): its file name, or "".
std::string control_net_name(const ModelEntry & e) {
    for (size_t i = 0; i + 1 < e.args.size(); i++) {
        if (e.args[i] == "--control-net") {
            return fs::u8path(e.args[i + 1]).filename().u8string();
        }
    }
    return {};
}

ModelEntry file_entry(const std::string & id, const std::string & path) {
    ModelEntry e;
    e.id   = id;
    e.name = fs::u8path(path).stem().u8string();
    e.kind = "file";
    e.args = { "-m", path };
    add_files(e);
    return e;
}

}  // namespace

bool is_model_path_option(const std::string & o) {
    static const char * const kOptions[] = {
        "-m",           "--model",       "--diffusion-model", "--high-noise-diffusion-model", "--vae",
        "--taesd",      "--tae",         "--clip_l",      "--clip_g",          "--clip_vision",                "--t5xxl",
        "--llm",        "--llm_vision",  "--control-net",     "--upscale-model",              "--photo-maker",
        "--audio-vae",  "--tokenizer",
    };
    for (const char * k : kOptions) {
        if (o == k) {
            return true;
        }
    }
    return false;
}

namespace {

bool whole_int(const std::string & v, long lo, long hi, long & out) {
    if (v.empty() || v.size() > 6 || v.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    out = std::strtol(v.c_str(), nullptr, 10);
    return out >= lo && out <= hi;
}

// "7", "7.5": digits with at most one point, 0 to 30.
bool valid_cfg(const std::string & v) {
    if (v.empty() || v.size() > 6 || v.find_first_not_of("0123456789.") != std::string::npos ||
        std::count(v.begin(), v.end(), '.') > 1 || v == "." || v.front() == '.' || v.back() == '.') {
        return false;
    }
    return std::strtod(v.c_str(), nullptr) <= 30.0;
}

// A sampler or scheduler name: sd-server knows which exist and refuses to start
// on one it does not, so only the shape is checked here.
bool valid_name(const std::string & v) {
    if (v.empty() || v.size() > 24 || v == "default") {
        return false;
    }
    for (unsigned char c : v) {
        if (!(std::islower(c) || std::isdigit(c) || c == '_' || c == '+' || c == '.')) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::vector<std::string> defaults_to_args(const std::vector<std::pair<std::string, std::string>> & defaults) {
    std::string steps, cfg, sampler, scheduler, width, height, clip_skip;  // the last valid value of each
    for (const auto & kv : defaults) {
        long n = 0;
        if (kv.first == "steps" && whole_int(kv.second, 1, 150, n)) {
            steps = kv.second;
        } else if (kv.first == "cfg" && valid_cfg(kv.second)) {
            cfg = kv.second;
        } else if (kv.first == "sampler" && valid_name(kv.second)) {
            sampler = kv.second;
        } else if (kv.first == "scheduler" && valid_name(kv.second)) {
            scheduler = kv.second;
        } else if (kv.first == "width" && whole_int(kv.second, 64, 4096, n)) {  // sd.cpp rounds it up
            width = kv.second;
        } else if (kv.first == "height" && whole_int(kv.second, 64, 4096, n)) {
            height = kv.second;
        } else if (kv.first == "clip_skip" && whole_int(kv.second, 1, 12, n)) {
            clip_skip = kv.second;
        }
    }
    std::vector<std::string> out;
    const auto               add = [&](const char * option, const std::string & value) {
        if (!value.empty()) {
            out.push_back(option);
            out.push_back(value);
        }
    };
    add("--steps", steps);
    add("--cfg-scale", cfg);
    add("--sampling-method", sampler);
    add("--scheduler", scheduler);
    add("--width", width);
    add("--height", height);
    add("--clip-skip", clip_skip);
    return out;
}

PresetSettings preset_settings(const std::vector<std::pair<std::string, std::string>> & defaults) {
    PresetSettings                 settings;
    const std::vector<std::string> args = defaults_to_args(defaults);
    for (size_t i = 0; i + 1 < args.size(); i += 2) {
        const std::string & option = args[i];
        const std::string & value  = args[i + 1];
        if (option == "--steps") {
            settings.steps = std::atoi(value.c_str());
        } else if (option == "--cfg-scale") {
            settings.cfg = static_cast<float>(std::atof(value.c_str()));
        } else if (option == "--sampling-method") {
            settings.sampler = value;
        } else if (option == "--scheduler") {
            settings.scheduler = value;
        } else if (option == "--width") {
            settings.width = std::atoi(value.c_str());
        } else if (option == "--height") {
            settings.height = std::atoi(value.c_str());
        } else if (option == "--clip-skip") {
            settings.clip_skip = std::atoi(value.c_str());
        }
    }
    return settings;
}

ModelEntry ModelLibrary::parse_preset(const std::string & id, const std::string & text) const {
    ModelEntry e;
    e.id   = id;
    e.name = id;
    e.kind = "preset";
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        line = trim(line);
        if (line.empty()) {
            continue;
        }
        if (line[0] == '#') {
            const std::string body  = trim(line.substr(1));
            const size_t      colon = body.find(':');
            if (colon == std::string::npos) {
                continue;
            }
            const std::string key   = lower(trim(body.substr(0, colon)));
            const std::string value = trim(body.substr(colon + 1));
            if (key == "name" && !value.empty()) {
                e.name = value;
            } else if (key == "defaults") {
                e.defaults = parse_defaults(value);
            } else if (key == "base") {
                e.base = value;
            } else if (key == "prompt") {
                e.prompt_starter = value;
            } else if (key == "negative") {
                e.negative_starter = value;
            }
            continue;
        }
        // A relative path after a model option comes from the models directory.
        if (!e.args.empty() && is_model_path_option(e.args.back()) && line[0] != '/' && line[0] != '-') {
            line = (fs::u8path(models_dir) / fs::u8path(line)).lexically_normal().u8string();
        }
        e.args.push_back(line);
    }
    add_files(e);
    return e;
}

std::vector<ModelEntry> ModelLibrary::list() const {
    std::vector<ModelEntry> presets, files;
    std::error_code         ec;
    for (fs::directory_iterator it(fs::u8path(presets_dir), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path p = it->path();
        if (lower(p.extension().u8string()) != ".txt" || !is_file(p)) {
            continue;
        }
        std::ifstream      f(p);
        std::ostringstream text;
        text << f.rdbuf();
        presets.push_back(parse_preset(p.stem().u8string(), text.str()));
    }
    ec.clear();
    for (fs::directory_iterator it(fs::u8path(models_dir), ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path    p    = it->path();
        const std::string name = p.filename().u8string();
        if (is_checkpoint_name(name) && is_file(p)) {
            files.push_back(file_entry(name, p.u8string()));
        }
    }
    const auto by_id = [](const ModelEntry & a, const ModelEntry & b) { return a.id < b.id; };
    std::sort(presets.begin(), presets.end(), by_id);
    std::sort(files.begin(), files.end(), by_id);
    presets.insert(presets.end(), files.begin(), files.end());
    return presets;
}

bool ModelLibrary::find(const std::string & id_in, ModelEntry & out, std::string & error) const {
    const std::string id = trim(id_in);
    if (id.empty()) {
        error = "no model given";
        return false;
    }
    if (id[0] == '/') {  // model.txt from before presets: a checkpoint's path
        if (!is_file(fs::u8path(id))) {
            error = id + " is not there";
            return false;
        }
        const fs::path    p      = fs::u8path(id);
        const bool        inside = p.parent_path().lexically_normal() == fs::u8path(models_dir).lexically_normal();
        out                      = file_entry(inside ? p.filename().u8string() : id, id);
        return true;
    }
    if (!is_plain_name(id)) {
        error = "not a model name: " + id;
        return false;
    }
    const fs::path preset = fs::u8path(presets_dir) / fs::u8path(id + ".txt");
    if (is_file(preset)) {
        std::ifstream      f(preset);
        std::ostringstream text;
        text << f.rdbuf();
        out = parse_preset(id, text.str());
        if (!out.missing.empty()) {
            error = "preset " + id + " names a file that is not there: " + out.missing[0];
            return false;
        }
        return true;
    }
    const fs::path file = fs::u8path(models_dir) / fs::u8path(id);
    if (is_checkpoint_name(id) && is_file(file)) {
        out = file_entry(id, file.u8string());
        return true;
    }
    error = "no model " + id + " in " + models_dir + " or " + presets_dir;
    return false;
}

bool ModelLibrary::remove(const std::string & id_in, const std::vector<std::string> & keep,
                          std::vector<std::string> & deleted, std::vector<std::string> & kept,
                          std::string & error) const {
    const std::string id = trim(id_in);
    if (!is_plain_name(id)) {
        error = "not a model name: " + id;
        return false;
    }
    const fs::path root   = fs::u8path(models_dir).lexically_normal();
    const auto     inside = [&](const std::string & f) {
        const fs::path rel = fs::u8path(f).lexically_normal().lexically_relative(root);
        return !rel.empty() && rel.is_relative() && *rel.begin() != "..";
    };
    const auto     norm      = [](const std::string & f) { return fs::u8path(f).lexically_normal().u8string(); };
    const fs::path preset    = fs::u8path(presets_dir) / fs::u8path(id + ".txt");
    const bool     is_preset = is_file(preset);
    const fs::path file      = fs::u8path(models_dir) / fs::u8path(id);
    if (!is_preset && !(is_checkpoint_name(id) && is_file(file))) {
        error = "no model " + id + " in " + models_dir + " or " + presets_dir;
        return false;
    }
    // The files every other preset names, with that preset's id; the variants
    // of this entry ("# base: <id>") go with it and do not count.
    std::vector<std::pair<std::string, std::string>> used;
    std::vector<fs::path>                            variants;
    for (const ModelEntry & e : list()) {
        if (e.kind != "preset" || (is_preset && e.id == id)) {
            continue;
        }
        if (e.base == id) {
            variants.push_back(fs::u8path(presets_dir) / fs::u8path(e.id + ".txt"));
            continue;
        }
        for (const auto & f : e.files) {
            used.emplace_back(norm(f), e.id);
        }
    }
    const auto user_of = [&](const std::string & f) -> std::string {
        for (const auto & u : used) {
            if (u.first == norm(f)) {
                return u.second;
            }
        }
        return {};
    };
    const auto kept_for_server = [&](const std::string & f) {
        for (const auto & k : keep) {
            if (norm(k) == norm(f)) {
                return true;
            }
        }
        return false;
    };
    std::vector<std::string> files;
    if (is_preset) {
        std::ifstream      in(preset);
        std::ostringstream text;
        text << in.rdbuf();
        in.close();
        const ModelEntry parsed = parse_preset(id, text.str());
        if (!parsed.base.empty()) {
            // A saved preset is settings on its base: the model files are the base's.
            std::error_code ec;
            if (!fs::remove(preset, ec) || ec) {
                error = "could not delete " + preset.u8string() + (ec ? ": " + ec.message() : "");
                return false;
            }
            deleted.push_back(preset.u8string());
            return true;
        }
        files = parsed.files;
    } else {
        const std::string other = user_of(file.u8string());
        if (!other.empty()) {
            error = id + " is part of preset " + other + "; delete that preset instead";
            return false;
        }
        if (kept_for_server(file.u8string())) {
            error = id + " is the model the server runs";
            return false;
        }
        files = { file.u8string() };
    }
    std::error_code ec;
    for (const auto & f : files) {
        if (!is_file(fs::u8path(f))) {
            continue;  // missing already
        }
        if (!inside(f) || !user_of(f).empty() || kept_for_server(f)) {
            kept.push_back(f);
            continue;
        }
        if (!fs::remove(fs::u8path(f), ec) || ec) {
            error = "could not delete " + f + (ec ? ": " + ec.message() : "");
            return false;
        }
        deleted.push_back(f);
    }
    if (is_preset) {
        if (!fs::remove(preset, ec) || ec) {
            error = "could not delete " + preset.u8string() + (ec ? ": " + ec.message() : "");
            return false;
        }
        deleted.push_back(preset.u8string());
    }
    for (const auto & v : variants) {
        if (fs::remove(v, ec) && !ec) {
            deleted.push_back(v.u8string());
        }
    }
    return true;
}

namespace {

// A preset's name: one line, not empty, at most 100 bytes.
bool valid_preset_name(const std::string & name) {
    return !name.empty() && name.size() <= 100 && name.find('\n') == std::string::npos &&
           name.find('\r') == std::string::npos;
}

// "Portrait, fast!" -> "portrait-fast"
std::string slug(const std::string & name) {
    std::string out;
    for (unsigned char c : name) {
        if (std::isalnum(c) && c < 0x80) {
            out.push_back(static_cast<char>(std::tolower(c)));
        } else if (!out.empty() && out.back() != '-') {
            out.push_back('-');
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    if (out.size() > 48) {
        out.resize(48);
    }
    return out.empty() ? "preset" : out;
}

// A default's value as "# defaults:" can hold it: one word of letters,
// digits and . _ + - : , / % (sampler names like dpm++2m, LoRA lists, a
// percent-encoded upscaler name like Latent%20(nearest-exact)).
bool valid_default(const std::string & key, const std::string & value) {
    static const char * const kKeys[] = { "steps",       "cfg",         "width",         "height",        "sampler",
                                          "scheduler",   "loras",       "hires_scale",   "hires_steps",   "hires_denoise",
                                          "hires_upscaler", "clip_skip" };
    bool known = false;
    for (const char * k : kKeys) {
        known = known || key == k;
    }
    if (!known || value.empty() || value.size() > 2000) {
        return false;
    }
    for (unsigned char c : value) {
        if (!(std::isalnum(c) && c < 0x80) && std::strchr("._+-:,/%", c) == nullptr) {
            return false;
        }
    }
    return true;
}

// False, with a message, when one of the defaults is not a setting a preset can keep.
bool check_defaults(const std::vector<std::pair<std::string, std::string>> & defaults, std::string & error) {
    for (const auto & kv : defaults) {
        if (!valid_default(kv.first, kv.second)) {
            error = "not a setting a preset can keep: " + kv.first + "=" + kv.second;
            return false;
        }
    }
    return true;
}

// The "# defaults:" line for the settings, with its newline; "" for none.
std::string defaults_line(const std::vector<std::pair<std::string, std::string>> & defaults) {
    if (defaults.empty()) {
        return "";
    }
    std::string line = "# defaults:";
    for (const auto & kv : defaults) {
        line += " " + kv.first + "=" + kv.second;
    }
    return line + "\n";
}

// True for a "# defaults: ..." comment line.
bool is_defaults_line(const std::string & line_in) {
    const std::string line = trim(line_in);
    if (line.empty() || line[0] != '#') {
        return false;
    }
    const std::string body  = trim(line.substr(1));
    const size_t      colon = body.find(':');
    return colon != std::string::npos && lower(trim(body.substr(0, colon))) == "defaults";
}

std::string read_file(const fs::path & p) {
    std::ifstream      in(p, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

bool write_file(const fs::path & p, const std::string & text) {
    const fs::path tmp = fs::u8path(p.u8string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << text;
        if (!out.good()) {
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

}  // namespace

bool ModelLibrary::free_id(const std::string & name, std::string & id, std::string & error) const {
    // <slug>, <slug>-2, ...
    const std::string stem = slug(name);
    for (int n = 1;; n++) {
        id = n == 1 ? stem : stem + "-" + std::to_string(n);
        std::error_code ec;
        if (!fs::exists(fs::u8path(presets_dir) / fs::u8path(id + ".txt"), ec) &&
            !fs::exists(fs::u8path(models_dir) / fs::u8path(id), ec)) {
            return true;
        }
        if (n > 999) {
            error = "no free id for " + name;
            return false;
        }
    }
}

bool ModelLibrary::new_preset(const std::string & name_in, const std::string & text, std::string & id,
                              std::string & error) const {
    const std::string name = trim(name_in);
    if (!valid_preset_name(name)) {
        error = "a preset needs a name of one line (at most 100 characters)";
        return false;
    }
    if (text.size() > 64 * 1024) {
        error = "a preset is at most 64 KB";
        return false;
    }
    if (parse_preset("new", text).files.empty()) {
        error = "the preset names no model (-m, --diffusion-model, ...)";
        return false;
    }
    if (!free_id(name, id, error)) {
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::u8path(presets_dir), ec);
    if (!write_file(fs::u8path(presets_dir) / fs::u8path(id + ".txt"), text)) {
        error = "could not write " + presets_dir + "/" + id + ".txt";
        return false;
    }
    return true;
}

bool ModelLibrary::create_preset(const std::string & name_in, const std::string & base_id,
                                 const std::vector<std::pair<std::string, std::string>> & defaults, std::string & id,
                                 std::string & error) const {
    const std::string name = trim(name_in);
    if (!valid_preset_name(name)) {
        error = "a preset needs a name of one line (at most 100 characters)";
        return false;
    }
    if (!check_defaults(defaults, error)) {
        return false;
    }
    ModelEntry base;
    if (!find(base_id, base, error)) {
        return false;
    }
    // The model's arguments: a checkpoint's file (by its name when it is in
    // the models folder), or the base preset's lines without its comments.
    std::string root = base.id;
    std::string args;
    if (base.kind == "preset") {
        if (!base.base.empty()) {
            root = base.base;
        }
        std::istringstream in(read_file(fs::u8path(presets_dir) / fs::u8path(base.id + ".txt")));
        for (std::string line; std::getline(in, line);) {
            line = trim(line);
            if (!line.empty() && line[0] != '#') {
                args += line + "\n";
            }
        }
    } else {
        const fs::path    p      = fs::u8path(base.args[1]);
        const bool        inside = p.parent_path().lexically_normal() == fs::u8path(models_dir).lexically_normal();
        args                     = "-m\n" + (inside ? p.filename().u8string() : p.u8string()) + "\n";
    }
    if (!free_id(name, id, error)) {
        return false;
    }
    std::string text = "# name: " + name + "\n# base: " + root + "\n";
    // the base's prompt starters: a variant is the same model with other settings
    if (!base.prompt_starter.empty()) {
        text += "# prompt: " + base.prompt_starter + "\n";
    }
    if (!base.negative_starter.empty()) {
        text += "# negative: " + base.negative_starter + "\n";
    }
    text += defaults_line(defaults);
    text += args;
    if (!write_file(fs::u8path(presets_dir) / fs::u8path(id + ".txt"), text)) {
        error = "could not write " + presets_dir + "/" + id + ".txt";
        return false;
    }
    return true;
}

bool ModelLibrary::read_preset(const std::string & id_in, std::string & text, std::string & error) const {
    const std::string id = trim(id_in);
    const fs::path    p  = fs::u8path(presets_dir) / fs::u8path(id + ".txt");
    if (!is_plain_name(id) || !is_file(p)) {
        error = "no preset " + id;
        return false;
    }
    text = read_file(p);
    return true;
}

bool ModelLibrary::write_preset(const std::string & id_in, const std::string & text, std::string & error) const {
    const std::string id = trim(id_in);
    const fs::path    p  = fs::u8path(presets_dir) / fs::u8path(id + ".txt");
    if (!is_plain_name(id) || !is_file(p)) {
        error = "no preset " + id;
        return false;
    }
    if (text.size() > 64 * 1024) {
        error = "a preset is at most 64 KB";
        return false;
    }
    if (parse_preset(id, text).files.empty()) {
        error = "the preset names no model (-m, --diffusion-model, ...)";
        return false;
    }
    if (!write_file(p, text)) {
        error = "could not write " + p.u8string();
        return false;
    }
    return true;
}

bool ModelLibrary::update_defaults(const std::string & id, const std::vector<std::pair<std::string, std::string>> & defaults,
                                   std::string & error) const {
    if (!check_defaults(defaults, error)) {
        return false;
    }
    std::string text;
    if (!read_preset(id, text, error)) {
        return false;
    }
    const std::string line = defaults_line(defaults);
    std::string       out;
    bool              placed = false;  // the new line is in out
    bool              header = true;   // still in the "# key: value" lines at the top
    size_t            after  = 0;      // where out stood after the last header comment
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);) {
        if (is_defaults_line(l)) {
            // the first one is replaced in place, a second one goes
            if (!placed) {
                out += line;
                placed = true;
            }
            after = out.size();
            continue;
        }
        const std::string t = trim(l);
        if (header && !t.empty() && t[0] != '#') {
            header = false;
        }
        out += l + "\n";
        if (header && !t.empty()) {
            after = out.size();
        }
    }
    if (!placed) {
        out.insert(after, line);
    }
    return write_preset(id, out, error);
}

bool ModelLibrary::remove_variant(const std::string & id_in, std::string & error) const {
    const std::string id = trim(id_in);
    std::string       text;
    if (!read_preset(id, text, error)) {
        return false;
    }
    if (parse_preset(id, text).base.empty()) {
        error = id + " is a model, not a saved preset; delete it on the Models tab";
        return false;
    }
    std::error_code ec;
    if (!fs::remove(fs::u8path(presets_dir) / fs::u8path(id + ".txt"), ec) || ec) {
        error = "could not delete " + id + (ec ? ": " + ec.message() : "");
        return false;
    }
    return true;
}

std::string model_family(const ModelEntry & e) {
    for (const char * opt : { "--diffusion-model", "-m", "--model" }) {
        for (size_t i = 0; i + 1 < e.args.size(); i++) {
            if (e.args[i] == opt) {
                return net_family(e.args[i + 1]);
            }
        }
    }
    return "";
}

std::string model_file(const ModelEntry & e) {
    for (const char * opt : { "--diffusion-model", "-m", "--model" }) {
        for (size_t i = 0; i + 1 < e.args.size(); i++) {
            if (e.args[i] == opt) {
                return fs::u8path(e.args[i + 1]).filename().u8string();
            }
        }
    }
    return e.files.empty() ? "" : fs::u8path(e.files[0]).filename().u8string();
}

std::string model_path(const ModelEntry & e, const std::string & models_dir) {
    std::string file;
    for (const char * opt : { "--diffusion-model", "-m", "--model" }) {
        for (size_t i = 0; file.empty() && i + 1 < e.args.size(); i++) {
            if (e.args[i] == opt) {
                file = e.args[i + 1];
            }
        }
    }
    if (file.empty() && !e.files.empty()) {
        file = e.files[0];
    }
    if (file.empty()) {
        return "";
    }
    const fs::path rel = fs::u8path(file).lexically_normal().lexically_relative(fs::u8path(models_dir).lexically_normal());
    if (rel.empty() || !rel.is_relative() || *rel.begin() == "..") {
        return "";
    }
    return rel.generic_u8string();
}

std::string part_reason(const ModelEntry & e) {
    if (e.kind != "file" || e.files.empty()) {
        return "";
    }
    const std::string part = net_part(e.files[0]);
    if (part.empty()) {
        return "";
    }
    const std::string family = net_family(e.files[0]);
    const std::string what   = part == "diffusion model" && !family.empty() ? "the " + family + " diffusion model" : "the " + part;
    const std::string others = part == "diffusion model" ? "a text encoder and a VAE"
                               : part == "text encoder"  ? "a diffusion model and a VAE"
                                                         : "a diffusion model and a text encoder";
    return fs::u8path(e.files[0]).filename().u8string() + " is only a part of a model (" + what + "): it runs together with " +
           others + ". Install the model from Get more, which brings all its files and a preset, or write a preset "
           "that names them (Help, Models: Presets)" +
           (part == "diffusion model" ? "; Make a preset on it in the web UI's Models tab writes one." : ".");
}

std::string load_reason(const std::string & sd_said) {
    if (sd_said.find("get sd version from file failed") != std::string::npos) {
        return "stable-diffusion.cpp does not know the model in it: its tensor names are in a layout it does not read "
               "(BFL's own FLUX.3 files are one). A GGUF made for stable-diffusion.cpp, as the catalog has them, runs.";
    }
    return sd_said;
}

EntryFormat entry_format(const ModelEntry & e) {
    EntryFormat out;
    for (const std::string & file : e.files) {
        const NetFormat f = net_format(file);
        if (!f.label.empty() && (out.format.label.empty() || (out.format.loads && !f.loads))) {
            out.file   = fs::u8path(file).filename().u8string();
            out.format = f;
        }
    }
    return out;
}

std::string format_reason(const ModelEntry & e) {
    const EntryFormat f = entry_format(e);
    return f.format.label.empty() || f.format.loads ? "" : f.file + " is " + f.format.label + ": " + f.format.note;
}

namespace {

std::mutex  g_load_error_mutex;
std::string g_load_error_id, g_load_error_message;

}  // namespace

void set_load_error(const std::string & id, const std::string & message) {
    std::lock_guard<std::mutex> lock(g_load_error_mutex);
    g_load_error_id      = id;
    g_load_error_message = id.empty() ? "" : message;
}

std::string load_error_message(const std::string & id) {
    std::lock_guard<std::mutex> lock(g_load_error_mutex);
    return !id.empty() && id == g_load_error_id ? g_load_error_message : std::string();
}

namespace {

nlohmann::json load_error_json() {
    std::lock_guard<std::mutex> lock(g_load_error_mutex);
    if (g_load_error_id.empty()) {
        return nullptr;
    }
    return { { "id", g_load_error_id }, { "message", g_load_error_message } };
}

}  // namespace

std::string model_state_json(const std::string & active, const std::string & loaded, bool switching, bool standby) {
    const nlohmann::json out = { { "active", active },       { "loaded", loaded },
                                 { "switching", switching }, { "standby", standby },
                                 { "load_error", load_error_json() } };
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string models_json(const ModelLibrary & library, const std::string & active, const std::string & loaded,
                        bool switching, bool standby) {
    nlohmann::json list = nlohmann::json::array();
    for (const ModelEntry & e : library.list()) {
        nlohmann::json defaults = nlohmann::json::object();
        for (const auto & kv : e.defaults) {
            defaults[kv.first] = kv.second;
        }
        const EntryFormat f      = entry_format(e);
        nlohmann::json    format = nullptr;
        if (!f.format.label.empty()) {
            format = { { "file", f.file }, { "label", f.format.label }, { "note", f.format.note }, { "loads", f.format.loads } };
        }
        const std::string path = model_path(e, library.models_dir);
        nlohmann::json    item = { { "id", e.id },
                         { "name", e.name },
                         { "kind", e.kind },
                         { "bytes", e.bytes },
                         { "files", e.files },
                         { "missing", e.missing },
                         { "base", e.base },
                         { "control_net", control_net_name(e) },
                         { "family", model_family(e) },
                         { "model_file", model_file(e) },
                         { "part", e.kind == "file" && !e.files.empty() ? net_part(e.files[0]) : "" },
                         { "format", format },
                         { "prompt", e.prompt_starter },
                         { "negative", e.negative_starter },
                         { "defaults", defaults },
                         { "model_path", path } };
        // its info file and preview (lora_info.hpp), only when there
        if (!path.empty()) {
            const std::string file        = library.models_dir + "/" + path;
            const bool        has_preview = !find_preview_on_disk(file).empty();
            std::error_code   ec;
            const bool        has_sidecar = fs::is_regular_file(fs::u8path(sidecar_path(file)), ec);
            if (has_preview || has_sidecar) {
                const nlohmann::json extras = lora_list_extras(has_sidecar ? read_sidecar(file) : nlohmann::json::object(),
                                                               has_sidecar, has_preview);
                for (const char * key : { "preview", "preview_nsfw_level", "info", "lookup" }) {
                    if (extras.contains(key)) {
                        item[key] = extras[key];
                    }
                }
            }
        }
        list.push_back(item);
    }
    nlohmann::json out = { { "active", active }, { "loaded", loaded }, { "switching", switching },
                           { "standby", standby }, { "load_error", load_error_json() }, { "models", list } };
    // A file name that is not UTF-8 must not throw on an HTTP thread.
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string removed_json(const ModelLibrary & library, const std::vector<std::string> & deleted,
                         const std::vector<std::string> & kept, const std::string & active, const std::string & loaded) {
    nlohmann::json out = nlohmann::json::parse(models_json(library, active, loaded, false));
    out["deleted"]     = deleted;
    out["kept"]        = kept;
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string loras_json(const std::string & dir) {
    std::vector<std::pair<std::string, uint64_t>> files;
    std::set<std::string>                         present;  // every file, for the sidecars and previews
    std::error_code                               ec;
    const fs::path                                root = fs::u8path(dir);
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (it->is_regular_file(e2)) {
            const std::string rel = it->path().lexically_relative(root).generic_u8string();
            present.insert(rel);
            if (is_checkpoint_name(it->path().filename().u8string())) {
                const uint64_t size = it->file_size(e2);
                files.emplace_back(rel, e2 ? 0 : size);
            }
        }
    }
    std::sort(files.begin(), files.end());
    const auto exists = [&](const std::string & path) { return present.count(path) > 0; };
    nlohmann::json list = nlohmann::json::array();
    for (const auto & f : files) {
        nlohmann::json entry = { { "name", fs::u8path(f.first).stem().u8string() },
                                 { "path", f.first },
                                 { "bytes", f.second },
                                 { "family", net_family((root / fs::u8path(f.first)).u8string()) } };
        // what the LoRA's info file and preview say (lora_info.hpp), only when known
        const bool has_sidecar = exists(sidecar_path(f.first));
        const bool has_preview = !find_preview(f.first, exists).empty();
        if (has_sidecar || has_preview) {
            const nlohmann::json extras = lora_list_extras(has_sidecar ? read_sidecar((root / fs::u8path(f.first)).u8string())
                                                                      : nlohmann::json::object(),
                                                           has_sidecar, has_preview);
            for (const auto & kv : extras.items()) {
                entry[kv.key()] = kv.value();
            }
        }
        list.push_back(entry);
    }
    return nlohmann::json{ { "loras", list } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string model_files_json(const std::string & dir) {
    std::vector<std::pair<std::string, uint64_t>> files;
    std::error_code                               ec;
    const fs::path                                root = fs::u8path(dir);
    for (fs::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        if (!it->is_regular_file(e2)) {
            continue;
        }
        const std::string rel  = it->path().lexically_relative(root).generic_u8string();
        const std::string name = it->path().filename().u8string();
        if (is_checkpoint_name(name) || (rel.rfind("tokenizers/", 0) == 0 && lower(it->path().extension().u8string()) == ".json")) {
            const uint64_t size = it->file_size(e2);
            files.emplace_back(rel, e2 ? 0 : size);
        }
    }
    std::sort(files.begin(), files.end());
    nlohmann::json list = nlohmann::json::array();
    for (const auto & f : files) {
        const std::string full = (root / fs::u8path(f.first)).u8string();
        const bool        tok  = lower(fs::u8path(f.first).extension().u8string()) == ".json";
        nlohmann::json    format = nullptr;
        if (!tok) {
            const NetFormat nf = net_format(full);
            if (!nf.label.empty()) {
                format = { { "file", fs::u8path(f.first).filename().u8string() }, { "label", nf.label }, { "note", nf.note }, { "loads", nf.loads } };
            }
        }
        list.push_back({ { "path", f.first },
                         { "bytes", f.second },
                         { "part", tok ? "tokenizer" : net_part(full) },
                         { "family", tok ? "" : net_family(full) },
                         { "format", format } });
    }
    return nlohmann::json{ { "files", list } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string upscalers_json(const std::string & dir) {
    std::vector<std::pair<std::string, uint64_t>> files;
    std::error_code                               ec;
    for (fs::directory_iterator it(fs::u8path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        const std::string n    = lower(name);
        bool              ext  = false;
        for (const char * e : { ".pth", ".pt", ".safetensors", ".gguf" }) {
            const std::string x = e;
            ext = ext || (n.size() > x.size() && n.compare(n.size() - x.size(), x.size(), x) == 0);
        }
        if (ext && name[0] != '.' && is_file(it->path())) {
            files.emplace_back(name, size_of(it->path()));
        }
    }
    std::sort(files.begin(), files.end());
    nlohmann::json list = nlohmann::json::array();
    for (const auto & f : files) {
        list.push_back({ { "name", fs::u8path(f.first).stem().u8string() }, { "file", f.first }, { "bytes", f.second } });
    }
    return nlohmann::json{ { "upscalers", list } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

namespace {

// Whether an entry is a model for the APIs' model lists: not a saved preset
// (settings on a model), and not a checkpoint that a preset without a base
// stands for. The web UI's Models tab counts the same way.
bool counts_as_model(const ModelEntry & e, const std::vector<ModelEntry> & all) {
    if (!e.base.empty()) {
        return false;
    }
    if (e.kind != "file" || e.files.empty()) {
        return true;
    }
    for (const ModelEntry & o : all) {
        if (o.kind == "preset" && o.base.empty() &&
            std::find(o.files.begin(), o.files.end(), e.files.front()) != o.files.end()) {
            return false;
        }
    }
    return true;
}

}  // namespace

std::string sd_models_json(const ModelLibrary & library) {
    nlohmann::json                list    = nlohmann::json::array();
    const std::vector<ModelEntry> entries = library.list();
    for (const ModelEntry & e : entries) {
        if (!e.missing.empty() || e.files.empty() || !counts_as_model(e, entries)) {
            continue;
        }
        // No hashes: hashing gigabytes on the console for a label is not worth it.
        list.push_back({ { "title", e.id },
                         { "model_name", e.name },
                         { "filename", e.files.front() },
                         { "hash", nullptr },
                         { "sha256", nullptr },
                         { "config", nullptr } });
    }
    return list.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string openai_models_json(const ModelLibrary & library) {
    nlohmann::json                list    = nlohmann::json::array();
    const std::vector<ModelEntry> entries = library.list();
    for (const ModelEntry & e : entries) {
        if (e.missing.empty() && !e.files.empty() && counts_as_model(e, entries)) {
            list.push_back({ { "id", e.id }, { "object", "model" }, { "owned_by", "ps5sd" } });
        }
    }
    const nlohmann::json out = { { "object", "list" }, { "data", list } };
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string checkpoint_id(const ModelLibrary & library, const std::string & checkpoint) {
    std::string name = trim(checkpoint);
    if (name.size() > 2 && name.back() == ']') {
        const size_t open = name.rfind(" [");
        if (open != std::string::npos) {
            name = trim(name.substr(0, open));
        }
    }
    if (name.empty()) {
        return {};
    }
    const std::vector<ModelEntry> entries = library.list();
    for (const ModelEntry & e : entries) {
        if (e.id == name) {
            return e.id;
        }
    }
    for (const ModelEntry & e : entries) {
        if (e.name == name) {
            return e.id;
        }
    }
    return {};
}

std::string options_json(const std::string & checkpoint) {
    const nlohmann::json out = { { "samples_format", "png" }, { "sd_model_checkpoint", checkpoint } };
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string checkpoint_from_options(const std::string & body) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_object() && j.contains("sd_model_checkpoint") && j["sd_model_checkpoint"].is_string()) {
        return j["sd_model_checkpoint"].get<std::string>();
    }
    return {};
}

std::string info_json(const std::string & version, const std::string & sd_version, const std::string & sd_commit) {
    const nlohmann::json out = { { "name", "PS5SD" },
                                 { "version", version },
                                 { "sd_cpp", { { "version", sd_version }, { "commit", sd_commit } } } };
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string api_key_from_bytes(const unsigned char * bytes, size_t n) {
    static const char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz234567";
    std::string       out;
    unsigned          buffer = 0;
    int               bits   = 0;
    for (size_t i = 0; i < n; i++) {
        buffer = (buffer << 8) | bytes[i];
        bits += 8;
        while (bits >= 5) {
            out.push_back(kAlphabet[(buffer >> (bits - 5)) & 31]);
            bits -= 5;
        }
    }
    if (bits > 0) {
        out.push_back(kAlphabet[(buffer << (5 - bits)) & 31]);
    }
    return out;
}

std::string api_key_groups(const std::string & key) {
    std::string out;
    for (size_t i = 0; i < key.size(); i++) {
        if (i > 0 && i % 4 == 0) {
            out.push_back(' ');
        }
        out.push_back(key[i]);
    }
    return out;
}

bool valid_api_key(const std::string & key) {
    if (key.empty()) {
        return false;
    }
    for (char c : key) {
        if (!((c >= 'a' && c <= 'z') || (c >= '2' && c <= '7'))) {
            return false;
        }
    }
    return true;
}

std::string auth_json(const std::string & key) {
    return nlohmann::json{ { "enabled", !key.empty() }, { "key", key } }.dump();
}

bool png_from_json(const std::string & body, std::string & png, std::string & error) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object() || !j.contains("image") || !j["image"].is_string()) {
        error = "the body must be {\"image\": \"<base64 PNG>\"}";
        return false;
    }
    std::string in = j["image"].get<std::string>();
    if (in.rfind("data:", 0) == 0) {
        const size_t comma = in.find(',');
        in                 = comma == std::string::npos ? std::string() : in.substr(comma + 1);
    }
    png.clear();
    png.reserve(in.size() / 4 * 3);
    unsigned buffer = 0;
    int      bits   = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') {
            v = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            v = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            v = c - '0' + 52;
        } else if (c == '+') {
            v = 62;
        } else if (c == '/') {
            v = 63;
        } else if (c == '=' || c == '\n' || c == '\r') {
            continue;
        } else {
            error = "the image is not base64";
            return false;
        }
        buffer = (buffer << 6) | static_cast<unsigned>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            png.push_back(static_cast<char>((buffer >> bits) & 0xff));
        }
    }
    static const char kSignature[] = "\x89PNG\r\n\x1a\n";
    if (png.size() < 8 || png.compare(0, 8, kSignature, 8) != 0) {
        error = "the image is not a PNG";
        return false;
    }
    const auto params = j.find("parameters");
    if (params != j.end() && params->is_string() && !params->get<std::string>().empty()) {
        png = png_with_text(png, "parameters", params->get<std::string>());
    }
    return true;
}

namespace {

uint32_t png_crc(const std::string & bytes) {
    static uint32_t table[256];
    static bool     ready = false;
    if (!ready) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
            }
            table[n] = c;
        }
        ready = true;
    }
    uint32_t c = 0xffffffffu;
    for (unsigned char b : bytes) {
        c = table[(c ^ b) & 0xff] ^ (c >> 8);
    }
    return c ^ 0xffffffffu;
}

void put_u32(std::string & out, uint32_t v) {
    out.push_back(static_cast<char>(v >> 24));
    out.push_back(static_cast<char>(v >> 16));
    out.push_back(static_cast<char>(v >> 8));
    out.push_back(static_cast<char>(v));
}

}  // namespace

std::string png_with_text(const std::string & png, const std::string & keyword, const std::string & text) {
    // the signature (8), then IHDR: its length, "IHDR", 13 bytes, its CRC
    const size_t after_ihdr = 8 + 4 + 4 + 13 + 4;
    if (png.size() < after_ihdr || png.compare(12, 4, "IHDR") != 0) {
        return png;
    }
    const std::string body = "tEXt" + keyword + std::string(1, '\0') + text;
    std::string       chunk;
    put_u32(chunk, static_cast<uint32_t>(body.size() - 4));
    chunk += body;
    put_u32(chunk, png_crc(body));
    return png.substr(0, after_ihdr) + chunk + png.substr(after_ihdr);
}

std::string edited_image_name(const std::string & dir, long long t) {
    const std::time_t tt = static_cast<std::time_t>(t);
    std::tm           tm = {};
    localtime_r(&tt, &tm);
    char stem[64];
    std::snprintf(stem, sizeof(stem), "sd_%04d%02d%02d_%02d%02d%02d_edit", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int n = 1;; n++) {
        const std::string name = std::string(stem) + (n == 1 ? "" : std::to_string(n)) + ".png";
        std::error_code   ec;
        if (!fs::exists(fs::u8path(dir) / fs::u8path(name), ec) || n > 999) {
            return name;
        }
    }
}

std::string error_json(const std::string & message, const std::string & code) {
    nlohmann::json error = { { "message", message } };
    if (!code.empty()) {
        error["code"] = code;
    }
    return nlohmann::json{ { "error", error } }.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string id_from_json(const std::string & body) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_object() && j.contains("id") && j["id"].is_string()) {
        return j["id"].get<std::string>();
    }
    return {};
}

std::string settings_json(const AppSettings & settings) {
    return nlohmann::json{ { "tv_images", settings.tv_images },
                           { "tv_api_key", settings.tv_api_key },
                           { "fan", settings.fan },
                           { "fan_target", settings.fan_target },
                           { "image_metadata", settings.image_metadata },
                           { "usb_copy", settings.usb_copy },
                           { "default_presets", settings.default_presets } }
        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool apply_settings(const std::string & body, AppSettings & settings, std::string & error) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        error = "the body must be a JSON object, like {\"tv_images\": false}";
        return false;
    }
    AppSettings next = settings;
    if (j.contains("tv_images")) {
        if (!j["tv_images"].is_boolean()) {
            error = "tv_images must be true or false";
            return false;
        }
        next.tv_images = j["tv_images"].get<bool>();
    }
    if (j.contains("tv_api_key")) {
        if (!j["tv_api_key"].is_boolean()) {
            error = "tv_api_key must be true or false";
            return false;
        }
        next.tv_api_key = j["tv_api_key"].get<bool>();
    }
    if (j.contains("image_metadata")) {
        if (!j["image_metadata"].is_boolean()) {
            error = "image_metadata must be true or false";
            return false;
        }
        next.image_metadata = j["image_metadata"].get<bool>();
    }
    if (j.contains("usb_copy")) {
        const auto & u = j["usb_copy"];
        if (u.is_null() || (u.is_string() && u.get<std::string>().empty())) {
            next.usb_copy.clear();
        } else if (u.is_string() && usb_id_ok(u.get<std::string>())) {
            next.usb_copy = u.get<std::string>();
        } else {
            error = "usb_copy must be \"\" (off) or a drive id from \"usb0\" to \"usb7\"";
            return false;
        }
    }
    if (j.contains("fan")) {
        const auto & f = j["fan"];
        if (!f.is_string() || (f != "quiet" && f != "balanced" && f != "cool" && f != "manual")) {
            error = "fan must be \"quiet\", \"balanced\", \"cool\" or \"manual\"";
            return false;
        }
        next.fan = f.get<std::string>();
    }
    if (j.contains("fan_target")) {
        const auto & t = j["fan_target"];
        if (!t.is_number_integer() || t.get<int>() < 70 || t.get<int>() > 95) {
            error = "fan_target must be a whole number from 70 to 95";
            return false;
        }
        next.fan_target = t.get<int>();
    }
    if (j.contains("default_presets")) {
        const auto & d = j["default_presets"];
        if (!d.is_object()) {
            error = "default_presets must be an object, like {\"model.gguf\": \"preset-id\"}";
            return false;
        }
        for (const auto & kv : d.items()) {
            if (kv.value().is_null() || (kv.value().is_string() && kv.value().get<std::string>().empty())) {
                next.default_presets.erase(kv.key());
            } else if (kv.value().is_string() && !kv.key().empty()) {
                next.default_presets[kv.key()] = kv.value().get<std::string>();
            } else {
                error = "each default_presets value must be a preset id, \"\" or null";
                return false;
            }
        }
    }
    settings = next;
    return true;
}

}  // namespace ps5sd
