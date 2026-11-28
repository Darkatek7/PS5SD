// Whether a run will fit in the console's GPU memory, said before it runs
// (POST /ps5sd/v1/app/fit, the hint under Generate).
//
// Not a computation. sd.cpp decides at run time whether a graph runs in one
// piece or in segments, and evicts weights block by block, so what a run
// needs is not known in advance (docs/CONSOLE.md, "Memory"). What is known:
//
//   - the largest sizes measured on the console per model family, right after
//     a start (kLimits in mem_fit.cpp);
//   - GPU memory that earlier runs freed goes back to the pool in pieces.
//     Before 0.9.0 each GPU buffer needed one block, so a run larger than
//     every run since the model loaded could fail where it worked right after
//     a start. A buffer can now be made of several (patches/mesa/0010); until
//     that is measured for a family too (safe in kLimits), the warning stays.
//
// So the answer is "fits", "tight" (larger than anything measured, or than
// any run so far: it may fail, and a restart of PS5SD gives the most room)
// or "too_big" (measured not to fit). It warns; it never blocks a run. The one exception is LoRAs that
// stay next to the weights and leave too little for the run (lora_refusal, below).
//
// No console code in here, so ps5/app/tests builds it on the PC.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ps5sd {

struct FitQuery {
    std::string family;            // net_family of the loaded model: "SDXL", "FLUX.2 Klein 4B", ...
    int         width  = 0;        // the request's size
    int         height = 0;
    int         pass_width  = 0;   // the largest pass: the hires fix's target, else the size
    int         pass_height = 0;
    int         frames = 1;        // a video's frames
    bool        control = false;   // a guide image (ControlNet): its own limits ("<family> + ControlNet")
    int64_t     largest_ok = 0;    // width x height of the largest run that worked since the model loaded
    bool        other_model_before = false;  // another model ran in this start of PS5SD
    std::vector<std::string> loras;  // the paths of the request's "lora" list, as the web UI sends them
};

struct FitAnswer {
    std::string verdict;   // "fits", "tight", "too_big"
    std::string message;   // for the page: what it means and what helps; "" when it fits
};

// The query from a POST /sdcpp/v1/img_gen or vid_gen body (width, height,
// hires {enabled, scale}, video_frames); false with a message for a body that
// is not a JSON object or has no size.
bool fit_query_from_body(const std::string & body, FitQuery & q, std::string & error);

FitAnswer check_fit(const FitQuery & q);

// {"verdict", "message", "family", "width", "height", "frames"}
std::string fit_json(const FitQuery & q, const FitAnswer & a);

// LoRAs next to the weights: the one check that stops a run (sd_activity_job_allowed in main.cpp), and
// the fit hint says it before the run.
//
// sd.cpp merges a LoRA into the weights when they are not quantized. When they are (a GGUF, or a
// checkpoint loaded with --type), it keeps the LoRA next to them for the run ("apply lora at runtime"),
// and the LoRA takes its size in the memory pool. PS5SD ended in the first step when Krea 2 Turbo Q4_K_M
// (7.22 GB) ran with a LoRA of 1.56 GB: weights and LoRA left 3.26 GiB of the 11.44 GiB pool for the run.
// Without the LoRA 4.72 GiB were left, and it ran (docs/CONSOLE.md, "Krea 2 with a LoRA of 1.56 GB").
// So the weights and such LoRAs must leave kRunReserve, about the middle of the two.
constexpr uint64_t kRunReserve = 4ull << 30;

struct ModelWeights {
    std::string file;                     // the diffusion model: --diffusion-model, else --model or -m
    double      scale = 1.0;              // bytes in memory per byte of the file (--type converts while loading)
    bool        lora_at_runtime = false;  // LoRAs stay next to the weights instead of being merged into them
};

// From a model's sd-server arguments (ModelEntry::args).
ModelWeights model_weights(const std::vector<std::string> & args);

// "" when the weights and the LoRAs leave kRunReserve of the pool; else why the run does not start, with
// the LoRA size that fits next to these weights.
std::string lora_refusal(uint64_t weights_bytes, uint64_t lora_bytes, uint64_t pool_bytes);

// A LoRA as the fit route names it (its path in the LoRA folder, as GET loras lists it) as a path on disk;
// "" for a name that is empty, starts with "/" or has ".." in it.
std::string lora_path_in(const std::string & lora_dir, const std::string & name);

// The whole check: the loaded model's sd-server arguments and the LoRAs' paths on disk (as sd-server
// resolved them, or lora_path_in). size(path) is a file's size, 0 when it cannot be read. A file whose size
// cannot be read counts as 0 and goes into unreadable, so the caller can say so: the check may then let a
// run start that it would stop.
std::string lora_memory_check(const std::vector<std::string> & model_args, const std::vector<std::string> & lora_files,
                              uint64_t pool_bytes, const std::function<uint64_t(const std::string &)> & size,
                              std::vector<std::string> & unreadable);

}  // namespace ps5sd
