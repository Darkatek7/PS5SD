// Host test for mem_fit.cpp: the request body read as a fit query, and the
// verdicts against the sizes measured on the console.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#include "mem_fit.hpp"

#include <cstdio>
#include <string>

using namespace ps5sd;

namespace {

int failures = 0;

void check(bool ok, const std::string & what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what.c_str());
        ++failures;
    }
}

FitQuery query(const std::string & family, int w, int h, int frames = 1) {
    FitQuery q;
    q.family = family;
    q.width = q.pass_width = w;
    q.height = q.pass_height = h;
    q.frames = frames;
    return q;
}

void is(const FitQuery & q, const std::string & want, const std::string & what) {
    const FitAnswer a = check_fit(q);
    check(a.verdict == want, what + ": " + a.verdict + ", not " + want);
    check(a.verdict == "fits" ? a.message.empty() : !a.message.empty(), what + ": a message when it does not fit");
}

void test_body() {
    FitQuery    q;
    std::string error;
    check(fit_query_from_body(R"({"prompt":"x","width":832,"height":1216})", q, error), "an img_gen body");
    check(q.pass_width == 832 && q.pass_height == 1216 && q.frames == 1, "the size is the pass");
    check(fit_query_from_body(R"({"width":1024,"height":1024,"hires":{"enabled":true,"scale":1.5}})", q, error),
          "with the hires fix");
    check(q.width == 1024 && q.pass_width == 1536 && q.pass_height == 1536, "the hires target is the largest pass");
    check(fit_query_from_body(R"({"width":1024,"height":1024,"hires":{"enabled":false,"scale":2}})", q, error) &&
              q.pass_width == 1024,
          "the hires fix off");
    check(fit_query_from_body(R"({"width":1024,"height":1024,"control_image":"iVBOR..."})", q, error) && q.control,
          "a guide image");
    check(fit_query_from_body(R"({"width":1024,"height":1024})", q, error) && !q.control, "no guide image");
    check(fit_query_from_body(R"({"width":1024,"height":1024,"control":true})", q, error) && q.control,
          "a guide image named by the web UI");
    check(fit_query_from_body(R"({"width":832,"height":480,"video_frames":33})", q, error) && q.frames == 33,
          "a vid_gen body");
    check(!fit_query_from_body(R"({"prompt":"x"})", q, error) && !error.empty(), "no size");
    check(!fit_query_from_body("not json", q, error), "not JSON");
}

void test_verdicts() {
    // right after a start
    is(query("SDXL", 1024, 1024), "fits", "SDXL 1024");
    is(query("SDXL", 2048, 2048), "fits", "SDXL 2048, measured");
    is(query("SDXL", 2560, 2560), "fits", "SDXL 2560, measured (0.9.18)");
    is(query("SDXL", 3072, 3072), "fits", "SDXL 3072, measured (0.9.18)");
    is(query("SDXL", 4096, 4096), "tight", "SDXL over the measured size");
    {
        FitQuery g = query("SDXL", 1536, 1536);
        g.control  = true;
        is(g, "fits", "SDXL with a guide image, 1536 measured (0.9.18)");
        g = query("SDXL", 2048, 2048);
        g.control = true;
        is(g, "tight", "SDXL with a guide image, 2048 ran out (0.9.18)");
        check(check_fit(g).message.find("SDXL + ControlNet") != std::string::npos, "the guide image's limit is named");
        g.family = "FLUX.2 Klein 4B";
        is(g, "fits", "a guide image with a family without its own limit: the family's");
    }
    is(query("FLUX.2 Klein 4B", 1536, 1536), "fits", "Klein 4B 1536");
    is(query("FLUX.2 Klein 4B", 2048, 2048), "fits", "Klein 4B 2048, measured (patches/mesa/0010)");
    is(query("FLUX.2 Klein 4B", 2560, 2560), "tight", "Klein 4B over the measured size");
    is(query("FLUX.2 Klein 9B", 1024, 1024), "fits", "Klein 9B 1024, measured");
    is(query("FLUX.2 Klein 9B", 1536, 1536), "tight", "Klein 9B over the measured size");
    is(query("FLUX.3 Klein", 1024, 1024), "fits", "FLUX.3 Klein 1024");
    is(query("FLUX.3 Klein", 1536, 1536), "too_big", "FLUX.3 Klein 1536");
    is(query("Wan 1.3B", 832, 480, 33), "fits", "Wan 33 frames");
    is(query("Wan 1.3B", 832, 480, 81), "fits", "Wan 81 frames, measured");
    is(query("Wan 1.3B", 832, 480, 97), "tight", "Wan 97 frames, not measured");
    is(query("Wan 5B", 1280, 704, 33), "fits", "Wan 2.2 TI2V 1280x704, 33 frames, measured");
    is(query("Wan 5B", 1280, 704, 49), "tight", "Wan 2.2 TI2V 49 frames at 1280x704, not measured");
    is(query("", 768, 768), "fits", "an unknown family at a usual size");
    is(query("FLUX.1", 1024, 1024), "fits", "an unmeasured family at 1024");
    is(query("FLUX.1", 1536, 1536), "tight", "an unmeasured family above 1024");
    check(check_fit(query("SD 3", 2048, 2048)).message.find("Not measured") != std::string::npos,
          "an unmeasured family says so");
    check(check_fit(query("SDXL", 4096, 4096)).message.find("Lower the size.") != std::string::npos,
          "a tight run says what to lower");
    {
        FitQuery v = query("Wan 1.3B", 832, 480, 97);
        check(check_fit(v).message.find("Lower the size or the frames.") != std::string::npos, "a video: the frames");
    }

    // after other runs
    FitQuery q = query("SDXL", 2048, 2048);
    q.largest_ok = 1024 * 1024;
    is(q, "fits", "SDXL 2048 after 1024 (it runs in segments, patches/sdcpp/0067)");
    q = query("FLUX.2 Klein 4B", 1536, 1536);
    q.largest_ok = 1024 * 1024;
    is(q, "fits", "Klein 4B 1536 after 1024 (buffers of several blocks, patches/mesa/0010)");
    q = query("Z-Image", 1536, 1536);
    q.largest_ok = 1024 * 1024;
    is(q, "tight", "Z-Image 1536 after 1024, not measured");
    q.largest_ok = 1536 * 1536;
    is(q, "fits", "Z-Image 1536 again");
    q = query("SDXL", 1024, 1024);
    q.other_model_before = true;
    is(q, "fits", "SDXL 1024 after another model");
    q = query("Anima", 1536, 1536);
    q.largest_ok = 1024 * 1024;
    is(q, "fits", "Anima 1536 after 1024 (1.10.0)");
    is(query("Anima", 2048, 2048), "tight", "Anima 2048, not measured");
    q = query("FLUX.3 Klein", 1024, 1024);
    q.other_model_before = true;
    is(q, "fits", "FLUX.3 Klein 1024 after another model (1.8.4, Q4_K and Q6_K)");
    q = query("Z-Image", 1280, 1280);
    q.other_model_before = true;
    is(q, "tight", "Z-Image 1280 after another model, before a run of its own");
    check(check_fit(q).message.find("Another model ran before this one, and this one has not run yet.") == 0,
          "nothing ran since the switch: the message says so");
    q.largest_ok = 1024 * 1024;
    check(check_fit(q).message.find("Larger than every run since the model loaded, and another model ran before it.") == 0,
          "after runs and a switch: since the model loaded, not since PS5SD started");
    q.other_model_before = false;
    check(check_fit(q).message.find("Larger than every run since the model loaded. It may") == 0,
          "after runs of the one model");
    q = query("SDXL", 832, 1216);
    q.pass_width  = 1248;
    q.pass_height = 1824;
    q.largest_ok  = 832 * 1216;
    is(q, "fits", "the same size with the hires fix again (the history counts the request's size)");
}

}  // namespace

// LoRAs next to the weights (lora_refusal), with the console's pool (Vulkan0 total in app.log).
void test_loras() {
    FitQuery    q;
    std::string error;
    check(fit_query_from_body(
              R"({"width":1024,"height":1024,"lora":[{"path":"Famegrid.safetensors","multiplier":0.8},{"multiplier":1},{"path":""}]})",
              q, error) &&
              q.loras.size() == 1 && q.loras[0] == "Famegrid.safetensors",
          "the body's LoRA paths");
    check(fit_query_from_body(R"({"width":1024,"height":1024})", q, error) && q.loras.empty(), "no LoRAs");

    // the presets as the library hands them over (paths absolute)
    ModelWeights w = model_weights({ "--diffusion-model", "/data/PS5SD/models/diffusion_models/Krea-2-Turbo-Q4_K_M.gguf",
                                     "--llm", "/data/PS5SD/models/text_encoders/Qwen3VL-4B.gguf", "--vae",
                                     "/data/PS5SD/models/vae/wan_2.1_vae.safetensors", "--vae-tiling" });
    check(w.file == "/data/PS5SD/models/diffusion_models/Krea-2-Turbo-Q4_K_M.gguf", "the diffusion model is the file");
    check(w.scale == 1.0 && w.lora_at_runtime, "a GGUF: as stored, LoRAs at runtime");
    w = model_weights({ "-m", "/data/PS5SD/models/sdxl.safetensors", "--type", "q8_0" });
    check(w.file == "/data/PS5SD/models/sdxl.safetensors" && w.scale == 8.5 / 16 && w.lora_at_runtime,
          "a checkpoint loaded as q8_0: smaller, LoRAs at runtime");
    w = model_weights({ "--model=/data/PS5SD/models/sdxl.safetensors" });
    check(w.file == "/data/PS5SD/models/sdxl.safetensors" && w.scale == 1.0 && !w.lora_at_runtime,
          "a 16-bit checkpoint: LoRAs merged");
    w = model_weights({ "-m", "/data/PS5SD/models/a.gguf", "--lora-apply-mode", "immediately" });
    check(!w.lora_at_runtime, "LoRAs merged when the preset says so");
    w = model_weights({ "-m", "/data/PS5SD/models/a.safetensors", "--lora-apply-mode=at_runtime" });
    check(w.lora_at_runtime, "LoRAs at runtime when the preset says so");
    check(model_weights({ "--vae", "/x/vae.safetensors" }).file.empty(), "no model");

    const uint64_t pool = 12280922112ull;  // 11.44 GiB
    const std::string famegrid = lora_refusal(7220000000ull, 1560000000ull, pool);
    check(!famegrid.empty(), "Krea 2 Q4_K_M with the LoRA of 1.56 GB that ended PS5SD");
    check(famegrid.find("(7.2 GB)") != std::string::npos && famegrid.find("(1.6 GB)") != std::string::npos &&
              famegrid.find("up to 0.7 GB") != std::string::npos,
          "the refusal names the sizes and what fits: " + famegrid);
    check(lora_refusal(7220000000ull, 0, pool).empty(), "Krea 2 without a LoRA runs (measured)");
    check(lora_refusal(7220000000ull, 700000000ull, pool).empty(), "Krea 2 with a LoRA of 0.7 GB");
    check(lora_refusal(5620000000ull, 450000000ull, pool).empty(), "FLUX.2 Klein 9B with its LoRAs runs (measured)");
    check(lora_refusal((uint64_t) (6940000000ull * 8.5 / 16), 1700000000ull, pool).empty(),
          "SDXL as q8_0 with a large LoRA");
    // FLUX.2 Klein 9B with 2.4 GB of LoRAs (console, 2026-11-28): 4.26 GB left, 4.29 GB needed
    const std::string edge = lora_refusal(5620000000ull, 2400000000ull, pool);
    check(edge.find("leave 4.26 GB") != std::string::npos && edge.find("needs about 4.30 GB") != std::string::npos,
          "just under the reserve, the two sizes differ: " + edge);
    check(famegrid.find("leave 3.5 GB") != std::string::npos && famegrid.find("needs about 4.3 GB") != std::string::npos,
          "otherwise one decimal: " + famegrid);
    const std::string huge = lora_refusal(8500000000ull, 100000000ull, pool);
    check(huge.find("no room for a LoRA") != std::string::npos, "a model that leaves no room: " + huge);
    check(lora_refusal(7220000000ull, 1560000000ull, 0).empty(), "no pool known: no refusal");

    // the whole check, as main.cpp runs it: paths as sd-server resolves them, sizes from a fake disk
    check(lora_path_in("/data/PS5SD/loras", "krea/Famegrid.safetensors") == "/data/PS5SD/loras/krea/Famegrid.safetensors",
          "a LoRA of the fit route in the LoRA folder");
    check(lora_path_in("/data/PS5SD/loras", "").empty() && lora_path_in("/data/PS5SD/loras", "/etc/x").empty() &&
              lora_path_in("/data/PS5SD/loras", "../models/a.gguf").empty(),
          "a fit route name that would leave the LoRA folder");
    const std::string krea  = "/data/PS5SD/models/diffusion_models/Krea-2-Turbo-Q4_K_M.gguf";
    const std::string fame  = "/data/PS5SD/loras/krea/Famegrid.safetensors";
    const std::string small = "/data/PS5SD/loras/krea/small.safetensors";
    const auto disk = [&](const std::string & p) -> uint64_t {
        return p == krea ? 7220000000ull : p == fame ? 1560000000ull : p == small ? 300000000ull : 0;
    };
    const std::vector<std::string> krea_args = { "--diffusion-model", krea, "--llm",
                                                 "/data/PS5SD/models/text_encoders/Qwen3VL-4B.gguf", "--vae-tiling" };
    std::vector<std::string>       unreadable;
    check(!lora_memory_check(krea_args, { fame }, pool, disk, unreadable).empty() && unreadable.empty(),
          "the check stops Krea 2 with Famegrid");
    check(lora_memory_check(krea_args, { small }, pool, disk, unreadable).empty() && unreadable.empty(),
          "the check lets Krea 2 run with a small LoRA");
    check(!lora_memory_check(krea_args, { small, fame }, pool, disk, unreadable).empty(), "the LoRAs count together");
    check(lora_memory_check(krea_args, {}, pool, disk, unreadable).empty(), "no LoRA: nothing to check");
    check(lora_memory_check({ "-m", "/data/PS5SD/models/sdxl.safetensors" }, { fame }, pool, disk, unreadable).empty() &&
              unreadable.empty(),
          "a 16-bit checkpoint merges its LoRAs: no check, no size read");
    check(lora_memory_check(krea_args, { "/data/PS5SD/loras/gone.safetensors", fame }, pool, disk, unreadable).size() > 0 &&
              unreadable.size() == 1 && unreadable[0] == "/data/PS5SD/loras/gone.safetensors",
          "a LoRA without a size is reported, and the others still count");
    check(lora_memory_check({ "--diffusion-model", "/data/PS5SD/models/x.gguf" }, { fame }, pool, disk, unreadable).empty() &&
              unreadable.size() == 1 && unreadable[0] == "/data/PS5SD/models/x.gguf",
          "a model without a size is reported");
}

int main() {
    test_body();
    test_verdicts();
    test_loras();
    std::printf("%s (%d failure%s)\n", failures == 0 ? "ok" : "FAILED", failures, failures == 1 ? "" : "s");
    return failures == 0 ? 0 : 1;
}
