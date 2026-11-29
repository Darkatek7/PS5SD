// What mem_fit.hpp says.
#include "mem_fit.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

#include "json.hpp"

namespace ps5sd {

namespace {

// Measured on the console (FW 13.00, 0.8.1, docs/CONSOLE.md "Memory"), each right after a start, one step.
// The work of a run is width x height of its largest pass, times the frames of a video.
struct Limit {
    const char * family;   // net_family's label; "Wan" also matches "Wan 1.3B"
    int64_t      ok;       // the largest work that ran
    int64_t      too_big;  // the smallest work that did not run even after a start; 0: none found
    int64_t      safe;     // work that runs after other runs too (the size of most images)
    const char * ok_text;  // ok, for people
};

constexpr int64_t px(int w, int h, int frames = 1) { return (int64_t) w * h * frames; }

const Limit kLimits[] = {
    // 0.9.18: 1024 with the hires fix up to 3072x3072, one after the other (1386 s); 4096x4096 ran out of
    // memory after them (not tried right after a start)
    { "SDXL", px(3072, 3072), 0, px(3072, 3072), "3072x3072" },
    { "SD 2.1", px(1024, 1024), 0, px(1024, 1024), "1024x1024" },
    { "SD 1.5", px(1024, 1024), 0, px(1024, 1024), "1024x1024" },
    // 0.9.0: buffers of several blocks (patches/mesa/0010); 2048 also ran after 1024, 1536 and 1280
    { "FLUX.2 Klein 4B", px(2048, 2048), 0, px(2048, 2048), "2048x2048" },
    // 0.9.7: Q4_0 with Qwen3-8B, 1024x1024 right after a start and warm (0.9 GiB left in one block)
    { "FLUX.2 Klein 9B", px(1024, 1024), 0, px(1024, 1024), "1024x1024" },
    // 1.8.4: Q4_K and Q6_K at 1024x1024 right after a switch, Q6_K after Q4_K at 1024 (2026-11-22). The 896 of
    // 0.7 was Q6_K after Q4_K, before buffers of several blocks (patches/mesa/0010)
    { "FLUX.3 Klein", px(1024, 1024), px(1536, 1536), px(1024, 1024), "1024x1024" },
    { "Z-Image", px(1536, 1536), 0, px(1024, 1024), "1536x1536" },
    // 1.10.0: Turbo Q8_0 with Qwen3 0.6B, 1536x1536 after two runs at 1024 (6.8 GiB left in one block); the
    // model's card names 1536 as its largest size
    { "Anima", px(1536, 1536), 0, px(1536, 1536), "1536x1536" },
    // 0.9.18: xinsir's Canny ControlNet (2.4 GB more weights, more CPU heap): 1024 with the hires fix to
    // 1536x1536 ran after 1024; 2048x2048 ran the CPU heap out after it
    { "SDXL + ControlNet", px(1536, 1536), 0, px(1536, 1536), "1536x1536" },
    // 0.9.1: 81 frames after 33 and 49, with CausVid
    { "Wan 1.3B", px(832, 480, 81), 0, px(832, 480, 81), "832x480, 81 frames" },
    // 0.9.6: Wan 2.2 TI2V 5B, 1280x704 with 33 frames right after a start (2.48 GiB left in one block);
    // 832x480 with 33 frames after smaller runs
    { "Wan 5B", px(1280, 704, 33), 0, px(832, 480, 33), "1280x704, 33 frames" },
};

const Limit * limit_for(const std::string & family) {
    for (const Limit & l : kLimits) {
        if (family == l.family) {
            return &l;
        }
    }
    return nullptr;
}

// What helps, for a run that may not fit.
const char * lower_text(const FitQuery & q) {
    return q.frames > 1 ? "Lower the size or the frames."
           : q.pass_width != q.width || q.pass_height != q.height ? "Lower the size or the hires scale."
                                                                  : "Lower the size.";
}

std::string size_text(const FitQuery & q) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%dx%d", q.pass_width, q.pass_height);
    return q.frames > 1 ? std::string(buf) + ", " + std::to_string(q.frames) + " frames" : std::string(buf);
}

}  // namespace

bool fit_query_from_body(const std::string & body, FitQuery & q, std::string & error) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (!j.is_object()) {
        error = "the body must be the JSON object of an img_gen or vid_gen request";
        return false;
    }
    auto integer = [&](const char * key, int fallback) {
        const auto it = j.find(key);
        return it != j.end() && it->is_number() ? (int) it->get<double>() : fallback;
    };
    q.width  = integer("width", 0);
    q.height = integer("height", 0);
    if (q.width <= 0 || q.height <= 0) {
        error = "the body needs \"width\" and \"height\"";
        return false;
    }
    q.frames      = std::max(1, integer("video_frames", 1));
    // a guide image: the request's own control_image, or "control": true (the web UI, which sends no image)
    const auto control = j.find("control_image");
    const auto flag    = j.find("control");
    q.control          = (control != j.end() && control->is_string() && !control->get<std::string>().empty()) ||
                (flag != j.end() && flag->is_boolean() && flag->get<bool>());
    // the web UI's LoRA list: [{"path", "multiplier"}]
    q.loras.clear();
    const auto loras = j.find("lora");
    if (loras != j.end() && loras->is_array()) {
        for (const auto & l : *loras) {
            if (l.is_object() && l.contains("path") && l["path"].is_string() && !l["path"].get<std::string>().empty()) {
                q.loras.push_back(l["path"].get<std::string>());
            }
        }
    }
    q.pass_width  = q.width;
    q.pass_height = q.height;
    const auto hr = j.find("hires");
    if (hr != j.end() && hr->is_object() && hr->value("enabled", false)) {
        const double scale = hr->contains("scale") && (*hr)["scale"].is_number() ? (*hr)["scale"].get<double>() : 1.0;
        if (scale > 1.0) {
            // the server's rounding of the hires target (a multiple of 8)
            q.pass_width  = (int) std::lround(q.width * scale / 8.0) * 8;
            q.pass_height = (int) std::lround(q.height * scale / 8.0) * 8;
        }
    }
    return true;
}

FitAnswer check_fit(const FitQuery & in) {
    // a guide image: the family's limits with its ControlNet, where they were measured
    FitQuery q = in;
    if (q.control && limit_for(q.family + " + ControlNet") != nullptr) {
        q.family += " + ControlNet";
    }
    const int64_t work = px(q.pass_width, q.pass_height, q.frames);
    const int64_t size = px(q.width, q.height);
    const Limit * l    = limit_for(q.family);
    if (l != nullptr && l->too_big > 0 && work >= l->too_big) {
        return { "too_big", "Too large for the console's memory: " + q.family + " runs up to about " + l->ok_text +
                                ", measured, and " + size_text(q) + " does not. " + lower_text(q) };
    }
    if (l != nullptr && work > l->ok) {
        return { "tight", "Larger than anything measured with " + q.family + " on the console (up to " + l->ok_text +
                              "). It may run out of memory. " + lower_text(q) };
    }
    // A family no one measured (FLUX.1, SD 3, Wan 14B, ...): the usual sizes, but not more without a word.
    if (l == nullptr && work > px(1024, 1024)) {
        return { "tight", "Not measured on the console with " + (q.family.empty() ? std::string("this model") : q.family) +
                              " above 1024x1024. It may run out of memory. " + lower_text(q) };
    }
    // Memory that earlier runs freed is not all usable again: a run larger than any before it may not
    // find room, unless it is a size that runs after others too.
    const bool    history = q.largest_ok > 0 || q.other_model_before;
    const int64_t safe    = l != nullptr ? l->safe : px(1024, 1024);
    if (history && work > safe && size > q.largest_ok) {
        // largest_ok counts this model's runs only: another model's runs left the memory in pieces too
        const std::string why =
            q.largest_ok == 0 ? "Another model ran before this one, and this one has not run yet."
            : q.other_model_before ? "Larger than every run since the model loaded, and another model ran before it."
                                   : "Larger than every run since the model loaded.";
        return { "tight", why + " It may run out of memory now; right after a restart of PS5SD it has the most room. " +
                              lower_text(q) };
    }
    return { "fits", "" };
}

std::string fit_json(const FitQuery & q, const FitAnswer & a) {
    return nlohmann::json{ { "verdict", a.verdict },
                           { "message", a.message },
                           { "family", q.family },
                           { "width", q.pass_width },
                           { "height", q.pass_height },
                           { "frames", q.frames } }
        .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

namespace {

// Bits per weight of a --type (ggml's block sizes); 0 for a name not known.
double type_bits(std::string t) {
    std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return (char) std::tolower(c); });
    static const struct {
        const char * name;
        double       bits;
    } kTypes[] = {
        { "f32", 32 },     { "f16", 16 },     { "bf16", 16 },   { "q8_0", 8.5 },   { "q6_k", 6.5625 },
        { "q5_1", 6 },     { "q5_0", 5.5 },   { "q5_k", 5.5 },  { "q4_1", 5 },     { "q4_0", 4.5 },
        { "q4_k", 4.5 },   { "iq4_nl", 4.5 }, { "iq4_xs", 4.25 }, { "q3_k", 3.4375 }, { "q2_k", 2.625 },
    };
    for (const auto & k : kTypes) {
        if (t == k.name) {
            return k.bits;
        }
    }
    return 0;
}

bool ends_with_ci(const std::string & s, const std::string & end) {
    if (s.size() < end.size()) {
        return false;
    }
    for (size_t i = 0; i < end.size(); i++) {
        if (std::tolower((unsigned char) s[s.size() - end.size() + i]) != std::tolower((unsigned char) end[i])) {
            return false;
        }
    }
    return true;
}

// Bytes as a file list shows them: "7.2 GB". down rounds down, for a limit.
std::string gb_text(double bytes, bool down = false) {
    const double gb = bytes / 1e9;
    char         buf[32];
    std::snprintf(buf, sizeof buf, "%.1f GB", down ? std::floor(gb * 10) / 10 : gb);
    return buf;
}

// Two decimals, rounded down or up: for two sizes that gb_text would show the same.
std::string gb_text_fine(double bytes, bool up) {
    const double gb = bytes / 1e9;
    char         buf[32];
    std::snprintf(buf, sizeof buf, "%.2f GB", up ? std::ceil(gb * 100) / 100 : std::floor(gb * 100) / 100);
    return buf;
}

}  // namespace

ModelWeights model_weights(const std::vector<std::string> & args) {
    std::string diffusion, model, type, mode;
    for (size_t i = 0; i < args.size(); i++) {
        std::string key = args[i], value;
        const size_t eq = key.find('=');
        if (key.rfind("--", 0) == 0 && eq != std::string::npos) {
            value = key.substr(eq + 1);
            key.erase(eq);
        } else if (i + 1 < args.size()) {
            value = args[i + 1];
        }
        if (key == "--diffusion-model") {
            diffusion = value;
        } else if (key == "--model" || key == "-m") {
            model = value;
        } else if (key == "--type") {
            type = value;
        } else if (key == "--lora-apply-mode") {
            mode = value;
        }
    }
    ModelWeights w;
    w.file             = !diffusion.empty() ? diffusion : model;
    const bool   gguf  = ends_with_ci(w.file, ".gguf");
    const double bits  = type_bits(type);
    const bool   quant = bits > 0 && bits < 16;
    // --type converts the weights of a checkpoint (16 bits, mostly) while loading; a GGUF's stay as stored
    if (!gguf && bits > 0) {
        w.scale = bits / 16;
    }
    // sd.cpp's "auto": at runtime when any weight is quantized
    w.lora_at_runtime = mode == "at_runtime" || (mode != "immediately" && (gguf || quant));
    return w;
}

std::string lora_refusal(uint64_t weights_bytes, uint64_t lora_bytes, uint64_t pool_bytes) {
    if (lora_bytes == 0 || pool_bytes == 0 || weights_bytes + lora_bytes + kRunReserve <= pool_bytes) {
        return "";
    }
    const double left = (double) pool_bytes - (double) weights_bytes - (double) lora_bytes;
    const double room = (double) pool_bytes - (double) kRunReserve - (double) weights_bytes;
    // just under the reserve both round to 4.3 GB: then the hundredths, what is left rounded down
    std::string left_text = gb_text(std::max(0.0, left)), need_text = gb_text(kRunReserve);
    if (left_text == need_text) {
        left_text = gb_text_fine(std::max(0.0, left), false);
        need_text = gb_text_fine(kRunReserve, true);
    }
    std::string text = "Not enough memory for these LoRAs with this model: its weights (" + gb_text(weights_bytes) +
                       ") and the LoRAs (" + gb_text(lora_bytes) + ") stay in memory during the run and leave " +
                       left_text + " of the console's " + gb_text(pool_bytes) + ". A run needs about " + need_text +
                       ", so PS5SD does not start it. ";
    text += room >= 0.1e9 ? "With this model, LoRAs of up to " + gb_text(room, true) + " together fit."
                          : "This model leaves no room for a LoRA.";
    return text;
}

std::string lora_path_in(const std::string & lora_dir, const std::string & name) {
    if (name.empty() || name[0] == '/' || name.find("..") != std::string::npos) {
        return "";
    }
    return lora_dir + "/" + name;
}

std::string lora_memory_check(const std::vector<std::string> & model_args, const std::vector<std::string> & lora_files,
                              uint64_t pool_bytes, const std::function<uint64_t(const std::string &)> & size,
                              std::vector<std::string> & unreadable) {
    unreadable.clear();
    if (lora_files.empty()) {
        return "";
    }
    const ModelWeights w = model_weights(model_args);
    if (!w.lora_at_runtime || w.file.empty()) {
        return "";
    }
    uint64_t lora = 0;
    for (const std::string & f : lora_files) {
        const uint64_t n = f.empty() ? 0 : size(f);
        if (n == 0) {
            unreadable.push_back(f);
        }
        lora += n;
    }
    const uint64_t file = size(w.file);
    if (file == 0) {
        unreadable.push_back(w.file);
    }
    return lora_refusal((uint64_t) ((double) file * w.scale), lora, pool_bytes);
}

}  // namespace ps5sd
