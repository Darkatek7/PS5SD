# On the console

Measurements of PS5SD on a real console. Each section names the build and the console it was taken on;
the figures come from `/data/PS5SD/app.log` and the kernel log (klogsrv), not from estimates.

## First run (2026-10-19)

| | |
|---|---|
| Console | FW 13.00, etaHEN, ShadowMountPlus, elfldr, ftpsrv, klogsrv |
| Build | CI run 39299629364 (`3771013`), without a display (`PS5SD_NO_DISPLAY`) |
| stable-diffusion.cpp | `b13a482` |
| Model | `sdxs-512-tinySDdistilled_Q8_0.gguf` (683 MB; f16 401 tensors, q8_0 209) |
| Request | the defaults: `a photograph of an astronaut riding a horse`, 512x512, 1 step, CFG 1, euler_a, seed 42 |
| Result | a correct 512x512 RGB PNG in `/data/PS5SD/outputs` |

### Start and end

- `scripts/ps5sd-app.sh deploy` uploads the title folder but does not register it. ShadowMountPlus has to
  rescan (`POST http://<console>:10101/api/v1/scan`, body `{"reset_attempts":true}`); after that
  `/user/app/PPSA99576` and `/user/appmeta/PPSA99576` exist and the launch payload can start it.
- `launch.elf` started the title: `EXEC /app0/eboot.bin [user] ... category=native_game`, then the payload
  exited with 0. The eboot's container magic is `4F 15 3D 1D` (the PS4 one; `libc.prx` has the PS5 one,
  `54 14 F5 EE`), and the system loads it anyway.
- A title that never opens a video output is not closed by the shell. It hid the splash and ran to the end;
  `PS5SD_VIDEOOUT` was not needed.
- `scripts/ps5sd-app.sh close` ended it within a few seconds. The kernel log shows
  `[AppMgr] Exit spawn failed : 0x80aa001a ELF path=exit`, followed by `onAppExit()` and `ProcessTerm()`:
  that failure is how `sceSystemServiceLoadExec("exit")` ends a title, not an error of the app.

### Devices and threads

- Vulkan0 is `PlayStation 5 GPU (RADV NAVI21)` with 11.44 GiB (12,280,922,112 bytes): the unified heap,
  the same pool as the CPU side's direct memory, as PS5LM measured.
- The CPU backend reports 2.13 GiB (2,291,924,992 bytes); it holds no weights in this run.
- `n_threads` is 11. By `patches/sdcpp/0002` (the mask's popcount minus two) the title's affinity mask has
  13 CPUs, against PS5LM's 5 for a payload.

### Times

| Phase | Time |
|---|---|
| Context (metadata only; weights are loaded lazily) | 0.6 s |
| Text encoder: load 196 tensors | 0.86 s |
| Text encoder: compute | 1.00 s |
| UNet: load 280 tensors, then 1 step | 0.72 s, then 1.24 s/it (1.25 s sampling) |
| TAESD: load 67 tensors, then decode | 0.20 s, then 0.32 s |
| `generate_image`, end to end | 2.58 s |

The text encoder's time includes its first-use costs; a second image in the same process should show how
much of the 1.00 s and the 1.24 s/it is warm-up. Not measured yet.

The auto probes on Vulkan0: flash attention on (normal 1.329 ms, flash 0.787 ms); conv2d and conv3d direct
off ("probe output check failed").

### Memory

`pool free` is the free part of the title's direct memory (`sceKernelAvailableDirectMemorySize`), out of
11.44 GiB. `cpu heap` is the SDK platform heap that `malloc` is wrapped onto.

| Point | Pool free | CPU heap (peak) |
|---|---|---|
| Before loading | 11.37 GiB | 0.05 GiB (0.05) |
| After loading the context | 11.21 GiB | 0.19 GiB (0.19) |
| After generating | 10.08 GiB | 0.39 GiB (0.64) |
| After freeing the model | 10.08 GiB | 0.39 GiB (0.64) |

- Weights: 651.92 MB, all on Vulkan0 (text encoder 159.13 MB, UNet 488.12 MB, TAESD 4.67 MB).
- Compute buffers, peak per phase: CLIP 1.42 MB, UNet 118.07 MB, TAESD decode 480.06 MB. At 512x512 the
  decoder needs four times the UNet's buffer.
- So one SDXS image at 512x512 costs about 1.3 GiB of the pool, and leaves about 10 GiB free.
- Freeing the model released 649.58 MB of parameter buffers in sd.cpp, but the pool's free figure did not
  rise: the memory stays with the allocator (RADV or the platform heap) rather than going back to the
  system. Whether a second load reuses it is not measured yet.

### Not measured yet

- SD-Turbo (`sd_turbo-f16-q8_0.gguf`, already on the console) and larger images.
- A second image in the same process (warm times, memory reuse).

## With a display (2026-10-19)

CI run 39307383624 (`0eb661e`), the first build with ps5-opengl (source-built at `217da45`), run one-shot
(`PS5SD_ONESHOT=1`) with the same request as above.

- `display: egl 1.4, 1920x1080, PS5 AGC`, then `screen ready`: the GL stack and RADV share the console.
- The screen costs about 0.35 GiB of the pool: 11.02 GiB free before loading, against 11.37 without it.
- `generate_image` took 1.9 s (2.6 s on the first run). The PNG is byte for byte the first run's.
- `close` ended it as before.

## The server, first start (2026-10-19)

Same build, server mode. It stopped before loading the model with a `std::filesystem` exception on the
path `""`: sd-server checks its embeddings directory (`--embd-dir`, empty by default) with the throwing
`fs::exists`, and on the console `stat("")` fails with `EINVAL`, where Linux gives `ENOENT`. Fixed in
`759699f` by never leaving that directory empty (docs/PORTING.md).

## The server (2026-10-19)

CI run 39310117858 (`759699f`), with a display, SDXS Q8_0.

- The model loaded and the server answered on `0.0.0.0:7860` within seconds; the app's loopback probe
  saw it and switched the status to "Ready". Pool free with the model loaded: 10.90 of 11.44 GiB.
- From the PC: `/sdcpp/v1/capabilities`, `/sdapi/v1/sd-models`, `/v1/models`, `/sdapi/v1/loras`, the
  web UI at `/` (28,600 bytes) and `/ps5sd/v1/gallery` (it lists `/data/PS5SD/outputs`) all answer.
- `POST /sdapi/v1/txt2img`, 512x512, one step, CFG 1, euler_a: 2.33 s for the first request, then
  0.28 to 0.32 s per image, measured on the PC around the whole request (HTTP, generation, PNG, base64).

## SDXL in the server (2026-10-19)

Local build (`51a0264`), with a display, SDXL Base 1.0 Q8_0 (5.04 GB) and `sdxl_vae_fp16_fix`
(`--vae`), both from `server-args.txt`. Two `POST /sdapi/v1/txt2img` requests, 1024x1024, 25 steps,
CFG 6, euler_a.

| Part | Time |
|---|---|
| Whole request | 77.4 s (the second one the same) |
| Sampling | 66.4 s: 2.46 s per step, 7.2 s for the first |
| Conditioning (both text encoders) | 4.3 to 4.6 s |
| VAE decode | 6.3 s, tiled (below) |
| Weights read for the request | about 8.8 s of the above: 3.9 s text encoders, 4.4 s UNet, 0.3 s VAE |

- The server loads the weights again for each request (the model manager keeps the context but not the
  tensors on the device). `--eager-load` has not been tried yet.
- Pool free: 11.02 GiB before loading, 10.89 GiB with the server up, 5.61 GiB after a request (the
  largest free part only; what was freed is free in smaller parts, see "Why freed GPU memory is not usable
  again").
- The VAE decode wanted 6.05 GB at once with 5.74 GB free, so sd.cpp fell back to 512x512 tiles by
  itself. The image shows no seams.

## Model switch, IllustXL and speed (2026-10-19)

Local build (model switch, `patches/sdcpp/0054`), with a display. Every variant below was a preset,
started through `POST /ps5sd/v1/app/models/active` without restarting the title.

- A switch takes 10 to 18 s from the request to "Ready": the server stops (after the job that runs),
  frees the model and loads the next one. The allocator reuses what the old model freed: from SDXL Q8_0
  to IllustXL f16, pool free went from 5.54 to 2.56 GiB, not by the new model's full 7 GB.
- Error answers: 404 for an unknown id, 400 for a body without one, 409 for a second switch while the
  first one runs.
- `--eager-load` reads every weight while the model loads (8.1 s for SDXL Q8_0), so the first request
  does not (68.4 s instead of 77 s). It does not keep them, see the VAE below.

SDXL Base Q8_0, 1024x1024, 25 steps, CFG 6, euler_a, seed 11:

| Variant | Request | Sampling | VAE decode |
|---|---|---|---|
| server defaults, second request | 76.4 s | 65.9 s | 5.7 s (tiles after an out-of-memory) |
| `--vae-tiling` (256 px tiles) | 70.3 s | 61.8 s | 8.0 s |
| `--vae-tiling --vae-tile-size 512` | 68.3 s | 61.8 s | 5.6 s |
| the same with `--conv-direct on` | 76.7 s | | |
| the same with `--cache-mode ucache` (`reset=0`) | 69.7 s | 63.2 s, no step skipped | |
| the same with `--cache-mode ucache --cache-option threshold=1.5` | 42.1 s | 35.6 s, 11 of 25 steps skipped | |
| `--vae-tiling --vae-tile-size 512`, build without a display | 67.9 s | 61.5 s | 5.5 s |

- **The reload on every request came from the VAE.** Without tiling, the decode of a 1024x1024 latent
  wants 5.95 GB at once. The model manager first moves the text encoders' and the UNet's weights out to
  make room, then still falls back to tiles. The next request reads those weights in again (about 9 s).
  With `--vae-tiling` from the start nothing is moved out and requests stay at 68 s.
- Direct convolution: sd.cpp's probe turns it off on this GPU ("probe output check failed"). Forced on,
  it is slower.
- UCache at threshold 1.5 gives the same scene with slightly softer detail, at 62% of the time
  (preset `sdxl-fast`).
- The dashboard costs nothing measurable: 2.46 s per step with and without the display build.
- Raehoshi IllustXL 1.1 (an SDXL finetune, 6.9 GB f16 safetensors, with the SDXL fp16-fix VAE), 1024x1024,
  28 steps: 185 s in f16, at 6.3 s per step, because with 2.56 GiB free the model manager streams UNet
  weights in during sampling. With `--type q8_0` (converted while loading, 13.9 s) it takes 75.6 s at
  2.46 s per step, and the image is almost the same.

## FLUX.3 Image Klein (2026-10-19)

Same build, preset `flux3-klein-q4`: `--diffusion-model flux3-image-klein-Q4_K.gguf` (leejet, 3.51 GB),
`--llm Qwen3VL-4B-Instruct-Q4_K_M.gguf` (2.50 GB), `--vae flux2-vae.safetensors`, `--vae-tiling
--vae-tile-size 512`. Two `POST /sdapi/v1/txt2img` requests, 1024x1024, 16 steps, CFG 1, euler.

| Part | First request | Second request |
|---|---|---|
| Whole request | 139.8 s | 127.7 s |
| Sampling | 124.3 s | 114.3 s, 7.1 s per step |
| Conditioning (Qwen3-VL) | | 7.1 s, of it 6.9 s reading its weights again |
| VAE decode (tiled) | 6.0 s | 5.7 s |

- The images are good, and text in the prompt comes out right ("a sign that says 'PS5SD'").
- The switch from SDXL took about 5 s to "Ready": sd.cpp loads FLUX's weights on the first request.
- Pool free after a request: 3.99 of 11.44 GiB. The text encoder's weights are moved out for the
  sampling and read in again by the next request (6.9 s).
- A ComfyUI int8 (`int8_tensorwise`, convrot) export of Klein from Civitai (5.83 GB) does not load:
  `sd_server()` returns 1 right after it has opened the three files, with no error in the log, with the
  int8 text encoder and with the Qwen3-VL GGUF alike. Not looked into further.

## The model downloader (2026-10-19/20)

Local builds with the downloader (16 connections, 8 MiB pieces), FW 13.00, Hugging Face over the
xet CDN. The PC on the same network fetched SDXS (683 MB) through the same code at 82 MB/s.

- `POST hf/search` (DNS through libSceNet, TLS with mbedTLS): answer in 0.57 s.
- FLUX.3 Klein Q6_K (4.87 GB), first build (each 256 KiB chunk `pwrite`n where it belongs, the
  `.part` `ftruncate`d to its size first): 66, 48, 20, 8, then 1 to 2 MB/s. A cancel stopped the
  transfer in about 1 s; the resume kept the 1.70 GB on disk; the run that finished it took 690 s
  (7.06 MB/s on average). The preset was written at the end.
- An SDXL Q8_0 generation while a download ran: 30 to 94 s per step instead of 2.46 s, and the
  download dropped to about 1 MB/s.
- Z-Image Turbo Q4_K (3.86 GB), the same build with timings: 64.6, 47.5, 18.3, 24.3, 7.9, 8.4, then
  0.5 to 2.3 MB/s, with the connections together in `pwrite` 9 to 23 s per second and an `fsync` taking
  up to 7.6 s. No piece failed.
- Whole pieces, one `pwrite` at a time, no `ftruncate` (the build now in the tree): the rest of the
  Z-Image file (1.25 GB) at 72 MB/s right after a start, done in 20 s; the next file (Qwen3-4B
  Q4_K_M, 2.50 GB, new) 28, 28, 22, 10, then 1.94 MB/s steady, with the single writer busy about 1 s
  per second and the `fsync` every 5 s taking 3 to 8 s.
- Two unplanned ends of the title (closed from the home screen; with no suspend point the system
  kills it after 40 s): the next start carried on from the `.part` (1.90 of 2.50 GB kept), not from
  zero.

Disk only, no network (`PS5SD_DL_WRITETEST`): 8 MiB `write()`s one after the other from the title,
90 s at most per test, 30 s pause between tests, in this order, while the downloader was idle:

| Test | Rate over time | Average |
|---|---|---|
| `/data`, new file, no `fsync` | 224, 230, 162, 26 MB/s | 1500 MB in 11.6 s |
| `/data`, new file, `fsync` every 64 MB | 34, 26, 37, 21, then 9 to 12, then 1.5 to 2.9 MB/s; single writes up to 6.7 s | 956 MB in 92.7 s |
| `/data`, preallocated (`ftruncate`), no `fsync` | 12.9, 8.7, then 1.9 MB/s; single writes up to 8.6 s | 235 MB in 92.8 s |
| USB (`/mnt/usb0`, exFAT), new file | 39, then 8 to 16 MB/s | 1107 MB in 90.3 s |
| `/data`, new file, no `fsync`, again | 9 to 16, then 1.5 to 2.9 MB/s | 461 MB in 92.4 s |

- About 1.4 GB go in at 230 MB/s; after that the title's writes to `/data` slow to about 2 MB/s, and
  30 s of rest do not bring the rate back. With or without `fsync` and preallocation the floor is the
  same. The limit is on the title's process; see the next section.
- ftpsrv (a payload) took a 1.5 GB upload from the PC into `/data` at 13.4 MB/s, with the title
  closed. A later upload ran at 83 MB/s (next section), so that number was not the disk's limit.

## The write limit is the title's, and the way around it (2026-10-20)

The limit is on the title's process, not on the disk: in the same minute that the title's writes were
down to 2 MB/s, ftpsrv wrote 4.86 GB from the PC into `/data/PS5SD/models` at a steady 83 MB/s
(59 s). A fresh start of the title gets the 1.4 GB at full speed again.

So the downloader now has ftpsrv write the files (`ftp_writer.cpp`): one FTP connection on
`127.0.0.1:2121`, and for each piece, in file order, `REST <offset>`, `STOR <part path>` and the piece
over a data connection. ftpsrv's `REST n` + `STOR` cuts the file at n and writes from there; a `REST`
past the end is refused (`551 Restart point beyond EOF`). Absolute paths with spaces work in `STOR`,
`SIZE` and `RNFR`/`RNTO`.

Disk only, from the title (`PS5SD_DL_WRITETEST`), one test right after the other in one process:

| Test | Rate over time | Average |
|---|---|---|
| `/data`, the title's own 8 MiB `write()`s | 223, 226, 216, then 64, 26, 21, 12, then 8.8 to 11.6 MB/s | 2282 MB in 61.2 s |
| the same, right after, through ftpsrv (8 MiB `STOR`s) | 78 to 89 MB/s from start to end; slowest piece 0.17 s | 6000 MB in 71.6 s |

The title could `unlink` the file that ftpsrv had made (uid 0, mode 0666).

With the downloader writing through ftpsrv (16 connections, 8 MiB pieces):

- SDXL Base 1.0 from the catalog (6.94 GB): 52 to 74 MB/s from start to end, done in 110.4 s
  (62.8 MB/s), the preset written. The sha256 of the file on the console (read back over FTP) is
  Hugging Face's.
- The same file, closed with `scripts/ps5sd-app.sh close` at 3.1 GB and started again: the `.part`
  held exactly the 392 pieces the record had, the next run kept them (3,288,334,336 bytes) and fetched
  the rest in 59.7 s. sha256 as above.
- The same file, closed from the home screen at about 2 GB (the system suspends and kills the title,
  so the last 5 s of the record are lost): the `.part` held 2,175,399,872 bytes, the record 232 done
  pieces. The next run kept those (1,946,157,056 bytes), its first write cut off the rest, and it
  finished; sha256 as above.

### When ftpsrv is not running

The title carries its own ftpsrv build (`/app0/ftpsrv/ps5sd-ftpsrv.elf`, from `third_party/ftpsrv` at
1.16-ng-stable with `patches/ftpsrv`). That copy listens on `127.0.0.1:2122` only, for both control and
passive data connections. It runs under the process name `ps5sd-ftpsrv`, so it and a user's
`ftpsrv.elf` never kill each other at start. A download or an upload first tries 2121, then 2122. If
nothing listens on either, the first one sends the ELF to elfldr on 9021, at most once per run of the
app, and waits up to 5 s for 2122. When it still does not answer, the file is written directly, as
before. A copy that was started stays up until the console restarts, so the next run of the app finds
it on 2122.

Measured on 2026-10-20 with a local build:

- The user's ftpsrv was stopped with its `KILL` command first, so nothing listened on 2121 or 2122.
- The title was started and SDXL Base 1.0 (6.94 GB) was downloaded from the web UI's API.
- The first download sent the ELF. `ps5sd-ftpsrv` answered on 2122 0.2 s later, and the whole file
  went through it.
- The rate was 37 to 54 MB/s the whole way, also past 1.4 GB, ending at 45.7 MB/s average (151.8 s).
  The title never fell to its 2 MB/s floor.
- The writer was busy 0.46 to 0.65 s per second, and no piece waited for it. So the download side set
  the rate, not the disk. The 62.8 MB/s run above went through the user's ftpsrv on another day.
- From the PC, 2122 stayed closed (loopback only).
- The file came out at full size and was renamed in place.

## Close from the home screen (2026-10-20)

Local build of the current tree (0.1.0, the downloader's new write path), with a display, plus a klog
heartbeat of the main loop for this test. The title was closed through the home screen's options menu
("Close Game") while the kernel log was recorded.

What the system does on "Close Game":

1. SceShellUI shows `AppClosingScene`, then `KillApp() appId=... withSuspend={1}, forceKill={0}`.
2. SceLncService suspends the title first (`suspendApp ... before kill`, `Suspend process`). The kernel
   needs the title to have passed a GPU suspend point (`sceAgcSuspendPoint`) recently. RADV passes one
   after every submission, ps5-opengl at the next present after a frame's submission. The kernel then
   saves the running waves itself (`gc_acq_cwsr_suspend_internal: all acqs are suspended`).
3. `BlockingKill()`, `Kill process`, `ProcessTerm()`.

No event reaches the title before it is suspended: `sceSystemServiceReceiveEvent` returned none, and
`sceSystemServiceGetStatus` only showed the title in the background. So a title cannot run its own quit
path (`/data/PS5SD/quit`) on a home-screen Close.

| Case | Suspend | Close to `ProcessTerm()` | 0xa0d0c00f / coredump |
|---|---|---|---|
| Idle (sdxl-base loaded) | 92 ms | 0.3 s | none |
| Downloading, 70 MB/s, fsync every 5 s | 300 ms | 0.5 s | none |
| Downloading, fsync only at the end (`PS5SD_DL_SYNC_S=0`) | 694 ms | 0.9 s | none |
| SDXL 1024x1024 generation, step 4 of 25 | 253 ms | 0.5 s | none |
| Downloading, main loop stalled (below) | never | killed after 7.8 s | **0xa0d0c00f, coredump** |
| Downloading through ftpsrv, 70 MB/s, at 2 GB of 6.9 | not postponed | not timed | none |
| Idle, quit file watched on its own thread (sdxl-base loaded) | not postponed | not timed | none |
| 6 Closes in a row, each followed by a new start (5 while a download ran through ftpsrv, 1 just after it finished) | not postponed, all 6 | not timed | none |

The failing case (00:33, pid 191, a 6.9 GB download at 65 to 70 MB/s, no generation):

- The main loop had stalls while the download ran: one pass took 13.4 s, several 1 to 2 s. From
  00:32:46 on it stopped completely; the heartbeat never came back. A separate thread of the title kept
  running.
- The Close came at 00:33:08. The kernel logged `Suspend pid=191 phase3 is postponed`, then
  `### Can't suspend pid:191 by timeout. (No suspendPoint for 25sec)` and
  `# exception: 0xa0d0c00f (CPU_FAULT_SUSPENDPOINT_TIMEOUT_IN_SUSPEND_ASYNC)`. The graphics queue showed a
  frame in flight that never finished (`gc_gfx_queue_status : in_frame=1`, `EVENT_WRITE does not
  finish`). The first failure (00:04, during a download on the earlier write path) looked the same.
- So the timeout is counted from the title's last suspend point, not from the Close. While the main loop
  is stuck, ps5-opengl passes none, and an idle server (RADV) passes none either.
- What stalls the main loop during a download is not known yet. It does not take the downloader's lock.
  Candidates: the GL present (`eglSwapBuffers`) waiting on that unfinished frame, and the once-a-second
  `access()` of `/data/PS5SD/quit`, on the disk the download is writing to.

Other observations:

- The download queue carries on after a Close: an SDXL checkpoint (6.94 GB) went on from the bytes
  already on disk after each of two Closes and finished complete.
- In the background the main loop keeps drawing at 60 Hz while idle. During a generation the frames
  take 300 to 870 ms, and the kernel logs `### suspendPoint timeout 200msec`; that did not stop the
  suspend.

What changed since the failures: the title no longer writes or `fsync`s the downloaded file itself
(ftpsrv does, above), and the quit file is looked for on a thread of its own, so an `access()` that
waits on the disk cannot hold up the main loop. The failure did not come back in 8 Closes (the
table's last three rows; the first of them still without the quit thread); the old build failed 1
in 5. Which change removed the cause is not established.

Since 0.9.17 a title thread passes `sceAgcSuspendPoint()` every 100 ms, so the 25 s are never reached
while the main loop is stuck: see "A Close during a stalled main loop (2026-10-28)" below.

## iLustMix portrait 832x1216: 73 s to 31 s (2026-10-20)

CI build `759699f` (before 0.1.0), FW 13.42. iLustMix v11.1 (an Illustrious SDXL finetune, 7.1 GB f16
safetensors with its own fp32 VAE), loaded from `model.txt`, options from `server-args.txt`.
`POST /sdapi/v1/txt2img`, CFG 6, seed 11, the time around the whole request on the PC.

832x1216, the size Illustrious is trained for, with `--type q8_0 --vae-tiling --vae-tile-size 512
--eager-load`:

| Sampler | Request |
|---|---|
| euler_a, 25 steps (the model page's recommendation) | 73.0 s |
| dpm++2m, `ays`, 10 steps (`presets/ilustmix-portrait.txt`) | 30.5 s (35.1 s in another run) |

- Side by side the same scene, as sharp, with a little more contrast with `ays`. The Align-Your-Steps
  schedule (SDXL noise levels) needs 10 steps where euler_a needs 20 to 25.
- The preset (`scripts/ps5sd-app.sh preset presets/ilustmix-portrait.txt`) holds these settings and
  `# defaults: width=832 height=1216 steps=10 cfg=6 sampler=dpm++2m scheduler=ays`.
- `--sampling-method`, `--scheduler`, `--steps` and `--cfg-scale` in `server-args.txt` are the defaults
  of a request that does not name them, on the A1111 route too. `-W`/`-H` are not: `/sdapi/v1/txt2img`
  without a size makes 512x512, so a client has to send 832x1216. The web UI takes the size from
  `/sdcpp/v1/capabilities` unless it has one saved.

<img src="images/ilustmix-portrait.jpg" alt="An anime-style woman with silver hair in a knit sweater in an autumn park, generated on a PS5 with the iLustMix portrait preset" width="384">

The preset's settings, 30 to 35 s: "1girl, adult woman, long silver hair, cream knit sweater, autumn
park, falling leaves, golden hour, warm backlight, gentle smile, upper body, looking at viewer,
masterpiece, best quality, amazing quality, very aesthetic, detailed eyes, perfect eyes", seed 2026.

Smaller portrait sizes, same settings:

| Size | Request |
|---|---|
| 768x1152 | 30.4 s |
| 704x1024 | 26.2 s |
| 640x960 | 24.2 s |
| 576x832 | 19.6 s |

All clean; from 640 px wide down, faces are softer at full size.

How the server options got there, at 1024x1024:

| Variant | Request |
|---|---|
| no `server-args.txt`, euler_a, 20 steps | 92.6 s |
| `--type q8_0 --vae-tiling --vae-tile-size 512`, euler_a, 20 steps | 56.4 s (71.3 s the first request) |
| the same with `--cache-mode ucache --cache-option threshold=1.5` | 34.9 s, visibly noisy and smeared |
| the same without UCache, dpm++2m, karras, 14 steps | 41.5 s |
| the same, dpm++2m, ays, 10 steps | 31.6 s |
| the same with `--eager-load` | 32.1 s for the first request, 32.0 s after |

- As with IllustXL above, `--type q8_0` (converted while loading) avoids the f16 weights being moved
  out and read again; the VAE tiles keep the decode from pushing them out too.
- UCache at threshold 1.5, which cost SDXL Base only some detail, ruins this finetune's images.
- `--eager-load` takes the first request from 71 to 32 s.

## LoRAs on a q8_0 model (2026-10-20)

0.1.0, FW 13.00. iLustMix v11.1 from `presets/ilustmix-portrait.txt` (`--type q8_0`, converted while
loading), with LCM-LoRA SDXL (`latent-consistency/lcm-lora-sdxl`, 394 MB) in `/data/PS5SD/loras`.
`POST /sdapi/v1/txt2img`, 832x1216, the prompt of the iLustMix section, seed 2026, the time around the
whole request on the PC.

| Request | Sampling | Request |
|---|---|---|
| dpm++2m, `ays`, 10 steps, CFG 6, no LoRA | 25.3 s (2.5 s/step) | 30.2 s |
| `lcm`, 6 steps, CFG 1.5, LCM-LoRA at 1.0 | 16.6 s (2.5 s/step) | 26.4 s |

- sd.cpp applies the LoRA "immediately" (2364 of 2364 tensors): `apply_loras` returns after 0.09 s,
  and the merge into the weights shows in the first step (4.0 s instead of 2.5 s). The other steps cost
  the same as without it. Memory after the request was the same (3.9 GiB of the pool free).
- The next request without the LoRA gave an image byte for byte equal to the one from before the LoRA,
  so taking it out again restores the q8_0 weights exactly.
- With a model of another family loaded (FLUX.3 Klein), the same request applied 0 of the 2364 tensors
  and logged each one as unused; the image is the model's own.
- The LCM image is clean at 6 steps, with a softer, more painted look than the `ays` one.

Two LoRAs at once, 1024x1024, `lcm`, 6 steps, CFG 1.5, seed 5, a building prompt, after a fresh start of
the server; pixel-art-xl (`nerijs/pixel-art-xl`, 170 MB) downloaded with `"kind": "loras"`:

| Request (in this order) | Step 1 | Steps 2 to 6 | Sampling | Request |
|---|---|---|---|---|
| A: LCM-LoRA | 3.9 s | 2.46 s | 16.3 s | 27.7 s |
| B: LCM-LoRA + pixel-art-xl | 15.3 s | 2.45 s | 27.6 s | 45.4 s |
| A again | 13.6 s | 2.46 s | 25.9 s | 42.2 s |
| B again | 15.4 s | 2.45 s | 27.7 s | 45.5 s |
| B once more | 2.4 s | 2.45 s | 14.8 s | 24.1 s |

- Both LoRAs are applied in full (2364 and 2166 tensors). A step costs the same with none, one or two.
- A change of the set costs time once, in the first step, while sd.cpp merges the new set into the
  q8_0 weights (and takes the old one out). The same set again costs nothing.
- "A again" gave A's image byte for byte, so taking pixel-art-xl out restores the weights exactly. B
  gave the same image each time.
- Before `patches/sdcpp/0058`, B failed on `/sdapi/v1/txt2img` with "invalid lora path" because the
  file had come after the server started; the web UI's route (`/sdcpp/v1/img_gen`) already refreshed
  the list.

## Hires fix at x1, and a run that does not fit (2026-10-21)

iLustMix v11.1 (preset `ilustmix-portrait`), 832x1216, 10 steps, CFG 6, seed 7, a cabin by a lake:

| Request | Request time | Size of the image |
|---|---|---|
| no hires fix | 30 s | 832x1216 |
| hires fix x1, `Latent`, strength 0.35, steps 0 | 57 s | 832x1216 |
| hires fix x1, `Lanczos`, strength 0.35, steps 0 | 63 s | 832x1216 |

- sd.cpp takes a scale of 1: the target is the first pass's size, and the second pass runs 10 of the 28
  steps of its schedule (`hires fix: scheduler_steps=28, denoising_strength=0.35`), 25.6 s of sampling.
- Both images keep the first one's picture with crisper detail; `Lanczos` at x1 resizes nothing, so it
  is image to image over the decoded first pass.

The same model at 2048x2048, 4 steps, failed after 24 s in the first sampling step. The log said why:

```
[W] model manager cannot make enough memory available on Vulkan0: need 512.00 MB device / 2866.11 MB budget, available 0.00 MB device / unlimited budget --- model_manager.cpp:2018
[E] sampling for image 1/1 failed after 18.50s --- image.cpp:907
```

The job's error was only `generate_image returned no results` until `patches/sdcpp/0065`. After the run,
5.71 of 11.44 GiB of the pool were free again.

In 0.8.1 this size fits: the run came after smaller images, see "Memory: what fits" below.

## The catalog's models, one image each (2026-10-22)

For the catalog's "about … an image": each model with its own defaults (size, steps, sampler), the prompt
`a stone lighthouse on a cliff above the sea, evening light, detailed`, seed 42, one image through
`POST /sdapi/v1/txt2img`, timed on the PC around the whole request. The first image after a switch, then a
second one ("warm").

| Model | Size, steps | First | Warm |
|---|---|---|---|
| FLUX.3 Image Klein Q4_K | 1024×1024, 16 | 136 s | 121 s |
| Z-Image Turbo Q4_K | 1024×1024, 8 | 87 s | 74 s |
| SDXL Base 1.0 Q8_0 (GGUF) | 1024×1024, 25 | 77 s | 68 s |
| SDXL Base 1.0 f16, loaded as Q8_0 | 1024×1024, 25 | 82 s | 68 s |
| SD-Turbo Q8_0 | 512×512, 4, CFG 1 | 2.7 s | 1.6 s |
| SDXS-512 Q8_0 | 512×512, 1, CFG 1 | 2.3 s | 0.3 s |

FLUX.3 Image Klein **Q6_K does not fit at 1024×1024**: with the model (7.18 GB of weights) loaded, 4.96 GiB
of the pool is free, and the first sampling step asks for 5,366 MB on the GPU against 5,078 MB available
(`model manager cannot make enough memory available`). The run fails after 0.24 s with the out-of-memory
reason of 0.7.1. Smaller sizes fit: 896×896 in 114 s, 768×768 in 78 s, 1024×768 in 105 s, 832×1216 in
130 s. The catalog's preset now defaults to 896×896.

This run came after FLUX.3 Klein Q4_K at 1024×1024 in the same session. Right after a start, and after a
switch from SDXL at 1024×1024, Q6_K fits at 1024×1024; see "Memory: what fits" below.

## FLUX.2 Klein 4B (2026-10-22)

leejet's GGUFs of FLUX.2 Klein 4B (Apache 2.0), with the Qwen3-4B Instruct 2507 Q4_K_M text encoder that
Z-Image Turbo uses (Klein was trained with Qwen3-4B; the Instruct weights load and give clean images) and
the FLUX.2 VAE, CFG 1, Euler, the lighthouse prompt of the catalog measurements, seed 42:

| Model | Weights | Size, steps | First | Warm | Pool free after |
|---|---|---|---|---|---|
| Q8_0 (4.30 GB) | 6.64 GB | 1024×1024, 4 | 46.7 s | 30.5 s | 3.92 GiB |
| Q4_0 (2.46 GB) | | 1024×1024, 4 | 43.7 s | 26.1 s | 4.71 GiB |

The warm Q8_0 image: 34.4 s of sampling the first time, 24.1 s after; the text encoder 5.6 s once (cached
for the same prompt), the VAE decode about 6 s. The catalog has Q8_0.

## Memory: what fits, and why runs failed (2026-10-22)

Each run below right after a start of the title (`ps5sd-app.sh close` and `launch`), one step, with
`-v` in `server-args.txt` so that sd.cpp logs its compute buffers. The weights load when the first request
needs them and the model manager evicts them block by block when memory runs short, so what a run needs
depends on the run before it.

| Model | Size | 0.8.0 | 0.8.1 (`patches/sdcpp/0067`) |
|---|---|---|---|
| SDXL Base Q8_0, CFG 6 | 1024×1024 | fits (UNet 984 MB) | 13.0 s, the same |
| SDXL Base Q8_0, CFG 6 | 1536×1536 | the batched step fails, the step without batching runs (32.7 s) | batched, in 17 segments (31.7 s) |
| SDXL Base Q8_0 | 2048×2048 | fits right after a start (17 segments, 58.7 s); fails after 1024 and 1536 | fits after them too (17 segments, 42.5 s) |
| FLUX.2 Klein 4B Q8_0 | 1024×1024 | fits (diffusion 1,120 MB) | the same |
| FLUX.2 Klein 4B Q8_0 | 1536×1536 | fails | fits, 27 segments (60 s) |
| FLUX.2 Klein 4B Q8_0 | 2048×2048 | fails | fails: one segment needs 4,489 MB, 4,089 MB free. Fits since 0.9.0 (`patches/mesa/0010`), see the next section |
| FLUX.3 Klein Q6_K | 1024×1024 | fits (794 MB), also after a switch from SDXL | the same |
| FLUX.3 Klein Q6_K | 1536×1536 | fails | fails: sd.cpp has no cut points for this network |
| Z-Image Turbo Q4_K | 1536×1536 | fits | |
| Wan 2.1 T2V 1.3B | 832×480, 33 frames | fits (diffusion 670 MB, VAE 826 MB at 128 px tiles) | |

What made runs fail:

- **The plan picks one piece when two would be needed.** sd.cpp runs a graph whole when it estimates that
  it fits next to the weights, and in segments (weights streamed per block) when it does not. On the
  console the estimate says "fits", the allocation goes through, and the check after it finds no room:
  `unet segment 1/1 (graph) failed during allocated capacity check`. `patches/sdcpp/0067` builds the graph
  again and runs it in segments then (`[W] unet does not fit in one piece; retrying in segments`).
- **Memory that earlier runs freed is not all usable again: the pool falls apart in pieces.** See the next
  section. A size that ran once keeps running, and so does a smaller one. A larger one can fail where it
  would run right after a start.

Two older measurements were such runs: FLUX.3 Klein Q6_K at 1024×1024 ("The catalog's models, one image
each") failed after FLUX.3 Klein Q4_K at the same size. It fits right after a start and after a switch from
SDXL. SDXL at 2048×2048 ("Hires fix at x1") failed after smaller images, and it fits now.

The web UI says before a run when it may not fit (`POST /ps5sd/v1/app/fit`, `ps5/app/mem_fit.cpp` has the
sizes of this table).

## Why freed GPU memory is not usable again: the pool in pieces (2026-10-22)

Freed memory does go back. PS5_Mesa's winsys (`src/amd/vulkan/winsys/ps5/radv_ps5_platform.c`) makes each
Vulkan buffer of one `sceKernelAllocateDirectMemory` block, which is physically contiguous, and a
destroyed buffer unmaps it and gives it back with `sceKernelReleaseDirectMemory` once the GPU is done
(`patches/mesa/0007`). What does not come back is one large free block: the weights, which load when a
request needs them, the CPU heap (it draws from the same pool) and the compute buffers lie mixed in the
pool, and the compute buffers leave holes between the others when they go. A buffer larger than the
largest hole cannot be made, however much is free in all.

`pool free` in app.log was `sceKernelAvailableDirectMemorySize`: one free part, the largest. ggml's
`Vulkan0 free` was about the same number (the winsys reported it as the heap's budget). Since 0.9.0 the line also
gives the sum of the free parts, how many there are and the largest (`pool_free` in `ps5/app/main.cpp`).
FLUX.2 Klein 4B Q8_0, right after a start, one step each:

| When | Free in all | Parts | The largest |
|---|---|---|---|
| Before loading | 11.01 GiB | 1 | 11.01 GiB |
| After loading (the weights load later) | 10.83 GiB | 1 | 10.83 GiB |
| After 1024×1024 | 7.23 GiB | 13 | 4.21 GiB |
| After 1536×1536 (in segments) | 7.13 GiB | 15 | 4.21 GiB |
| After 1024×1024 | 7.18 GiB | 14 | 4.21 GiB |
| After 1280×1280 (in segments: one piece needed more than 4.21 GiB) | 7.02 GiB | 15 | 4.21 GiB |

About 3 GiB is free in pieces after the first image, and stays so. Two ways to use it:

- **A large buffer of several parts**, mapped one after the other at one GPU address. Done in 0.9.0, see
  below.
- **Long-lived and short-lived memory apart**: weights from one end of the pool, compute buffers from the
  other, so the holes they leave are one. Not tried.

### Buffers of several blocks (`patches/mesa/0010`, 2026-10-22)

The winsys now makes a buffer that no free block holds whole from several, the largest first: it reserves
one range of the device-memory region, allocates block after block of the pool and maps each right after
the one before, so the GPU reaches the buffer at one address. It does so only outside the 32-bit window
and for buffers of 4 MiB and more; a placed mapping or a sparse bind of such a buffer is refused (they
need one block). The pool's available bytes, which RADV's heap budget is made of, are the sum of the free
blocks of 2 MiB and more.

The budget had a second fault: RADV's APU branch adds the visible VRAM heap's allocations to the VRAM
heap's, and the PS5 heap info gave both the driver's total, so the driver's bytes counted twice. ggml adds
the heaps' free bytes of an integrated GPU, and saw that much less. A first build of the patch, with the
sum but still the double count, showed `Vulkan0 free` 5.5 GB against 7.1 GiB in parts, and 1536 and 1280
still ran in segments after the capacity check failed; the patch counts the driver's bytes once.

FLUX.2 Klein 4B Q8_0 (`flux-2-klein-4b-quality-1024`), one sequence right after a start, one step, CFG 1:

| Run | First build (driver counted twice) | `0010` |
|---|---|---|
| 1024×1024 | 35.5 s | 36.1 s |
| 1536×1536 | 48.2 s, in segments | 30.7 s, in one piece (sampling 13.1 s) |
| 1024×1024 | 15.1 s | 11.3 s |
| 1280×1280 | 37.9 s, in segments | 20.0 s, in one piece |
| 2048×2048 | | 72.9 s (sampling 39.2 s, VAE decode 31.0 s) |

0.8.1 ran 1536×1536 in 27 segments (60 s) and failed at 2048×2048 ("Memory: what fits").

SDXL Base Q8_0 (`sdxl-base`), one sequence right after a start, 6 steps, CFG 6, euler_a:

| Run | Request | Sampling | VAE decode (512 px tiles) |
|---|---|---|---|
| 1024×1024 | 30.9 s | 19.9 s | 5.9 s |
| 1536×1536 | 54.5 s | 37.5 s | 15.8 s |
| 2048×2048 | 115.1 s | 82.4 s | 30.7 s |
| 1024×1024 | 21.4 s | 15.0 s | 5.7 s |

- With Klein, the gain at 1536 and 1280 came from the budget: those runs found one block large enough
  once the capacity check let them try, and no buffer of several blocks was made. After the first image
  `Vulkan0 free` is 4.75 GB with 4.43 GiB free in 10 parts: the budget is the sum.
- Less is free after the first Klein image than with the first build (4.43 against 7.1 GiB), likely
  because the model manager now keeps the text encoder loaded: the conditioning took 0.38 s on the second
  request, so its weights were not read again.
- Buffers of several blocks were made at 2048: two of 198 MiB (2 blocks each) with Klein, one of
  2160 MiB (2 blocks) with SDXL (`radv/ps5: a buffer of ... made of N blocks` in app.log). The images
  are right, with no seam. The console did not hang.
- The other families, each in one sequence right after a start, one step, all ran with no error and no
  buffer of several blocks: Z-Image Turbo 1024, 1536, 1024, 1536 (39.6 s both times); FLUX.3 Klein Q6_K
  1024, 896, 1024 (14.3 s the second time); Wan 2.1 T2V 1.3B 832×480 with 9 frames (65.3 s), then 33
  (165.6 s).
- `mem_fit.cpp` has 2048×2048 as measured for FLUX.2 Klein 4B, after other runs too.

## Longer videos with CausVid (2026-10-22)

0.9.0 with `patches/mesa/0010`, preset `wan21-t2v-1.3b` (Wan 2.1 T2V 1.3B, VAE in 128 px tiles), the
CausVid LoRA at 1, 832×480, 4 steps, CFG 1, euler, 16 frames per second. One sequence right after a
start, through `POST /sdcpp/v1/vid_gen`:

| Frames | Video | Request | Sampling | VAE decode |
|---|---|---|---|---|
| 33 | 2 s | 225.8 s | 80.4 s | 125.4 s |
| 49 | 3 s | 331.2 s | 138.8 s | 185.1 s |
| 81 | 5 s | 636.9 s | 325.1 s | 305.0 s |

- All three ran with no error and no buffer of several blocks; after each, 4.0 GiB were free in 6 or 7
  parts. The decode grows with the frames, the sampling faster (attention over all frames).
- The 81 frames keep the scene from the first to the last (a lighthouse on a cliff, waves breaking).
- The web UI and `mem_fit.cpp` take 81 frames as measured since 0.9.1.

## Faster video decoding (2026-10-22)

Half of a CausVid video's time was the VAE decode. The preset decoded in 128 px tiles at sd.cpp's default
overlap of 0.5: a tile moves on by half its size, so each pixel is decoded about three times. The same
33-frame video as above (seed 7), the tiling changed per request (`vae_tiling_params`):

| Tiles | Overlap | VAE decode | Request |
|---|---|---|---|
| 128 px | 0.5 (the preset up to 0.9.0) | 125.4 s | 225.8 s |
| 128 px | 0.25 | 69.6 s | 150.6 s |
| 192 px | 0.25 | 68.8 s | 150.6 s |
| 256 px | 0.25 | 54.9 s | 135.5 s |
| 128 px | 0 | 48.7 s | 130.4 s |

- Against the preset's decode, the middle frame differs by 0.7 of 255 on average at an overlap of 0.25,
  with no pattern. At an overlap of 0 the difference image shows the tile grid: the seams are visible.
- 256 px at 0.25 with 81 frames: decode 134.2 s instead of 305.0 s, the request 466.8 s instead of
  636.9 s. It made a buffer of 1296 MiB of 2 blocks (`patches/mesa/0010`); 256 px tiles ran out of memory
  before 0.9.0. The frames differ from the preset's as little as at 33.
- The catalog's Wan preset has `--vae-tile-size 256 --vae-tile-overlap 0.25` since 0.9.1, and the title
  gives the preset that 0.9.0 wrote the new text when it starts, unless it was changed
  (`update_catalog_presets` in `ps5/app/download_core.cpp`).

A small decoder instead of the VAE, `--taesd` (sd.cpp's TAEHV), with the same 33 and 81 frames:

| Decoder | 33 frames: decode | request | 81 frames: decode | request |
|---|---|---|---|---|
| Wan 2.1 VAE, 256 px at 0.25 | 54.9 s | 135.5 s | 134.2 s | 466.8 s |
| TAEHV `taew2_1` (madebyollin, 22.6 MB) | 6.85 s | 105.5 s | 14.5 s | 356.4 s |
| lightx2v's `lighttaew2_1` (45.3 MB) | 6.81 s | 110.5 s | 14.4 s | 356.4 s |

- TAEHV's frames are a little softer and darker than the VAE's (8.6 of 255 apart on average), the scene and
  its motion the same over all 81 frames. The catalog has it as a second Wan entry, `wan21-t2v-1.3b-tae`,
  which shares the model files.
- `lighttaew2_1` came out washed out, with a fine pattern of stripes (28.4 apart): sd.cpp b13a482 does not
  read it right. Not used.
- Whole, TAEHV asks for 20 GB for 33 frames. sd.cpp then retries with temporal tiling (7 GB, fails too)
  and then with tiles of 416×240 as well, which works; the log has the failed allocations and the system's
  "Internal Memory is running out". The decode times above include that. Tiled from the start
  (`--vae-tiling --temporal-tiling`, 256 px at 0.25), on 0.9.1's release build: decode 3.63 s, request
  90.4 s, with no error; the frame differs from the fallback's by 0.35 of 255. The catalog entry does that.
- The title passed `--tae` to sd-server unresolved (a path relative to the models folder) and the model did
  not load; it knew only `--taesd`. 0.9.1 resolves both.

## Faster SDXL (2026-10-22)

0.9.1's release build, FW 13.00. `POST /sdcpp/v1/img_gen`, seed 5, the request time on the PC and the
phases from `app.log` (sampling, `decode_first_stage`). Each request came after one that had loaded the
model and, with a LoRA, after one that had merged it into the weights.

SDXL Base 1.0 Q8_0 (preset `sdxl-base`), 1024x1024, a windmill above a village:

| Settings | Sampling | VAE decode | Request |
|---|---|---|---|
| euler_a, 25 steps, CFG 6 (the preset up to 0.9.1) | 61.7 s | 5.7 s | 68.1 s |
| dpm++2m, `ays`, 10 steps, CFG 6 | 24.6 s | 5.7 s | 31.6 s |
| DMD2 LoRA, `lcm`, 4 steps, CFG 1 | 6.4 s | 5.7 s | 13.3 s |
| DMD2 LoRA, `lcm`, 6 steps, CFG 1 | 9.6 s | 5.7 s | 16.3 s |
| SDXL-Lightning 8-step LoRA, euler, `sgm_uniform`, 8 steps, CFG 1 | 12.9 s | 5.7 s | 20.4 s |

- All five images are clean. `ays` at 10 steps is as detailed as euler_a at 25, with another layout of
  the same scene.
- A step takes 2.46 s at CFG 6 and 1.6 s at CFG 1, where the pass for the negative prompt is left out.

Illustrious finetunes, the prompt in tags (`no humans, scenery, stone lighthouse on a cliff, sea,
sunset, ...`):

| Model, size | Settings | Request |
|---|---|---|
| Raehoshi IllustXL 1.1, 1024x1024 | euler_a, 28 steps, CFG 6 (its preset) | 75.3 s |
| | dpm++2m, `ays`, 10 steps, CFG 6 | 31.6 s |
| | DMD2, `lcm`, 4 steps, CFG 1 | 12.2 s, grey and flat |
| | DMD2, `lcm`, 8 steps, CFG 1.5 | 26.5 s |
| iLustMix v11.1, 832x1216 | dpm++2m, `ays`, 10 steps, CFG 6 (its preset) | 30.6 s |
| | DMD2, `lcm`, 4 steps, CFG 1 | 10.2 s |
| | DMD2, `lcm`, 6 steps, CFG 1 | 13.3 s |

- iLustMix with DMD2 is clean at 4 steps.
- IllustXL with DMD2 at CFG 1 comes out grey and flat, with a fine pattern: with `lcm` and with
  `sgm_uniform`, at 4 and 6 steps, at a strength of 1 and of 0.8, and with euler. At CFG 1.5 and 8 steps
  it is clean, but then each step computes the negative prompt again: 26.5 s (sampling 19.6 s), against
  31.6 s for `ays` at 10 steps without the LoRA.

The VAE decode, with DMD2 at 4 steps (IllustXL; iLustMix for 832x1216):

| Size | 512 px tiles | 640 px tiles |
|---|---|---|
| 1024x1024 | 5.7 s (3x3 tiles) | 3.6 s (2x2) |
| 1536x1536 | 10.1 s | 8.0 s |
| 2048x2048 | 15.9 s | 14.2 s |
| 832x1216 | 3.9 s | 3.7 s |

- The images with 640 px tiles differ from the ones with 512 px by 0.5 to 0.7 of 255 on average, with no
  seams.
- No 640 px run fell back to smaller tiles (`app.log` has no "Reducing VAE decode tiles from 640x640").
- Whole (no tiles), 1024x640 and 1024x768 tiles at 1024x1024 ran out of memory, and sd.cpp retried with
  tiles of half the size. 1024x512 tiles took 4.3 s (3 tiles), 768 px tiles 5.3 s; at 832x1216 576 px
  took 4.4 s, and 448x640 2.6 s, but that suits only a portrait image.
- An overlap of 0.25 in the request changed nothing at 1536 and 2048 px: the image and the time were
  those of a request without `vae_tiling_params`. An overlap of 0.5 in the request made 1536x1536 slower
  (16.2 s instead of 10.4 s, 5x5 tiles instead of 4x4). So an image request without tiling settings is
  decoded as at 0.25, not at the 0.5 that `/sdcpp/v1/capabilities` lists; the reason is not found. Videos
  are decoded at 0.5 (see "Faster video decoding").
- At 1024 px the overlap cannot matter: sd.cpp's plan (`src/runtime/tiling.cpp`) needs neighbouring tiles
  to overlap and no point covered by three, which leaves 3 tiles of 512 px on a 1024 px side at any
  overlap. For the same reason 0 and 0.25 gave the same image at 1536 px.

`--eager-load` loads the weights when the model starts instead of at the first image.
`POST /sdapi/v1/txt2img` at the preset's defaults, right after switching to the preset:

| Preset | Switch | First image | Second image |
|---|---|---|---|
| `sdxl-base` up to 0.9.1 (euler_a, 25 steps, 512 px tiles) | 3.1 s | 77.3 s | 68.0 s |
| `ays`, 10 steps, 640 px tiles, `--eager-load` | 11.6 s | 29.3 s | 28.8 s |

- The same in a second round (12.1 s, 29.3 s, 28.8 s).

On a build with these changes (before 0.9.2), after the title had updated the presets that 0.9.1 wrote (`app.log`: "preset sdxl-full
updated to the catalog's current settings", the same for `sdxl-base`):

| Preset | Switch | First image | Second image |
|---|---|---|---|
| `sdxl-full` (the f16 checkpoint, converted to Q8_0 while it loads) | 17.7 s | 29.1 s | 28.7 s |
| `sdxl-base` | 8.6 s | 29.2 s | 28.8 s |
| `sdxl-base`, DMD2, `lcm`, 4 steps, CFG 1 | | 12.2 s | 11.2 s (decode 3.5 s) |

- 4.7 GiB of the pool free after the DMD2 images, no allocation failed.
- The catalog's `sdxl-base` and `sdxl-full` have these settings since 0.9.2, and the title gives the
  presets that 0.9.1 wrote the new text when it starts, unless they were changed. Adding DMD2, Lightning,
  CausVid or LCM-LoRA on the Create tab sets their sampler, steps and CFG.

## The console's readings (2026-10-22)

A build with the 0.9.3 changes, FW 13.00, `GET /ps5sd/v1/app/console` and the TV.

- A title cannot read the temperature, the power or the fan: the sensor calls answer `0x80020002`.
  ps5-exporter 0.2.0, a payload, can, and serves them on `127.0.0.1:9100/metrics`. Its metrics are in
  `ps5/app/tests/fixtures/ps5-exporter-0.2.0.txt`: 17 temperatures (`cpu`, `soc0` to `soc15`), the SoC's
  power as a raw value whose low 32 bits are milliwatts, the fan's duty from 0 to 1, and the CPU clock.
  There is no GPU reading and no fan speed.
- `std::thread::hardware_concurrency()` in the title is 16; PS5SD's CPU share is its `getrusage` time
  over 16 CPUs.

| | Idle, the model loaded | FLUX.2 Klein 4B, 1024x1024, 10 steps |
|---|---|---|
| SoC, hottest sensor | 44 °C | 68 °C after 20 s, 79 °C after 60 s |
| Power | 19.2–20.1 W | 94–109 W once it computes |
| Fan duty | 23.1% | 23.1% |
| PS5SD's CPU | 0–0.4% | up to 5% |

- The fan's duty did not move in that minute at 79 °C.
- "GPU busy" is the share of a second in which a job runs, not a reading of the GPU: it is 100% from
  the request to the image. For the first 20 s of that request it was 100% while the power stayed at
  20 W, the idle value, before the steps began.
- After a restart of the console (the exporter not running), PS5SD logged `ps5-exporter does not answer
  on 9100; sent the bundled copy to the ELF loader` at its first look, and the readings were there
  within seconds (0.9.3 with the 0.9.4 changes, 2026-10-22).

## Image to video: Wan 2.2 TI2V 5B (2026-10-23)

QuantStack's Q8_0 of Wan 2.2 TI2V 5B (5.40 GB), umt5-xxl Q4_K_M and the Wan 2.2 VAE (1.41 GB, f16), each test
right after a start of the title, with `--vae-tiling --vae-tile-size 256 --vae-tile-overlap 0.25`:

- sd.cpp counts 9977 MB of weights (text encoder 3480, model 5153, VAE 1344); they load as each part runs.
- From a picture (`init_image`), 1280x704 with 33 frames: 36 s a step, 196 s to decode, 2.48 GiB free in
  one block afterwards. 832x480 with 33 frames from a prompt: 11.7 s a step, 88 s to decode, 1.98 GiB left.
  512x288 with 9 frames: about 60 s at 6 steps.
- From a prompt alone, only 1280x704 came out right (9 frames, 20 steps, 222 s). At 832x480 and 512x288 the
  frames were washed out, almost white, with the shapes of the scene in them, at 6, 10 and 20 steps, at
  CFG 5 and 6 and flow shift 3 and 5, and with the VAE's tiling on or off. From a picture the same sizes
  were clean: the first frame is the picture and the last a little changed, so the VAE decodes right. The
  model is trained at 1280x704 (and 704x1280).
- `--tensor-type-rules "^vae\.=f32"` did not change the VAE's type (still f16, 1344 MB), and the VAE on
  the CPU (`--vae-on-cpu`) does not fit: the title has about 2 GB of CPU memory.

## FLUX.2 Klein 9B (2026-10-24)

leejet's Q4_0 of FLUX.2 Klein 9B (5.62 GB, FLUX Non-Commercial License), unsloth's Qwen3-8B Q4_K_M
(5.03 GB; Klein 9B was trained with Qwen3-8B) and the FLUX.2 VAE, 11.0 GB of files, on 0.9.6. 1024×1024,
4 steps, CFG 1, Euler, 512 px VAE tiles:

| Run | Time | Pool free after | Largest block |
|---|---|---|---|
| right after a start | 102 s | 2.96 GiB | 0.92 GiB |
| the next image | 49.4 s | | |
| with a Klein 9B LoRA at 1.0 (224 of 224 tensors applied) | 61.9 s | 3.21 GiB | 0.97 GiB |

The first image: 47.8 s for the first step, which loads the weights, then about 11 s a step (80.7 s of
sampling), and 6 s to decode. The Klein 4B Q8_0 makes the same image in about 30 s warm; the 9B has more
detail. Larger images are not measured: with under 1 GiB in one block left, 1536×1536 is unlikely to fit.

## PS5SD ended by a full CPU heap (2026-10-24)

A series of FLUX.2 Klein 9B images (1024x1024, `res_2s`, 6 steps, a Klein 9B LoRA, a new prompt each time)
ended the title at about the 13th image: the system logged "Internal Memory is running out", and a
`std::bad_alloc` that nothing caught ended the process (a coredump, back to the home screen). It came while the
model's weights were loaded again (the loader's progress, "step 3/198"), right after the run's GPU buffers
(1024 and 534 MiB): `malloc` takes its memory from the same direct-memory pool as the model and the GPU, which
had 0.97 GiB left. The loader's worker threads and sd-server's job thread did not catch it; since
`patches/sdcpp/0071` a run that runs out of CPU memory fails with a reason, and PS5SD keeps running.
On 0.9.8's release build the first image after a start with Klein 9B and `lenovo_flux_klein9b` (169 MB,
4 steps) ran out the same way, in segment 33 of 34 while its weights were loaded again: the log says
"loading tensors from '...flux-2-klein-9b-Q4_0.gguf': out of memory", the run failed with "Not enough
memory", PS5SD kept running, and the same request again made the image (57 s).

`patches/sdcpp/0072` runs such a job once more by itself. Right after a start that was not enough: Klein 9B
with lenovo failed four times in a row at the same place (segment 32 of 34), the fifth attempt ran. The cause
was the loader: on the PS5 the weights go into Vulkan buffers, so each of its threads read every tensor whole
into a buffer of its own first and kept it as large as the largest tensor it had read (85 MB for a layer of
Klein 9B). `patches/sdcpp/0073` copies such a tensor over in pieces of 8 MB. On 0.9.9's build, from a start:

| | Before 0073 | With 0073 |
|---|---|---|
| Klein 9B + lenovo, first image after a start | out of memory, 4 times | 109 s, first try |
| CPU heap after a request (peak) | 0.64 to 0.73 GiB (1.31 to 1.35) | 0.53 to 0.58 GiB (0.69 to 0.72) |
| Loading the weights the first time | 13.9 s | 14.0 s |

The image is the same to the bit (seed 11, the townhouse prompt). Four images with `res_2s` and a Klein 9B LoRA
left the heap at 0.58 GiB and 1.46 GiB of the pool free; SDXL Q8_0 made a 1024x1024 image in 30 s, as before.

The CPU heap after each request, the same series on 0.9.7 from a start:

| Images | sd.cpp's conditioning cache: 4 prompts | 1 prompt (PS5SD's default after 0.9.7) |
|---|---|---|
| 1 | 0.64 GiB | 0.64 GiB |
| 4 | 0.73 GiB | 0.70 GiB |
| 8 | 0.80 GiB | 0.73 GiB |
| 12 | 0.83 GiB | |

Each cached prompt of Klein 9B holds about 30 MB (Qwen3-8B's states). Its weights moving in and out of the
pool added another 30 to 70 MB twice. With one prompt cached (`--conditioning-cache-size 1`, the same prompt
with a new seed still skips the encoder), the heap grows about 10 MB an image; the peak, 1.33 GiB, is in
the first request after a start.

LoRAs in diffusers' names for FLUX.2 (PEFT, `transformer_blocks.N.ff.linear_in`,
`single_transformer_blocks.N.attn.to_qkv_mlp_proj`) applied 128 of 280 tensors in sd.cpp, the attention
of the double blocks only; `patches/sdcpp/0070` maps the rest, and `lenovo_flux_klein9b` applies 280 of
280 (58 s with Klein 9B at 4 steps).

## The fan (2026-10-24)

The PS5 drives its fan towards a target temperature. `/dev/icc_fan`'s autoservo object (ioctl `8F08` to
read, `8F07` to write, 28 bytes) has it in byte 5; the interface is from drakmor/fan_target. A payload may
open the device on 13.00. Selector 0 is the SoC with 91 °C; 1, 2 and 3 had 90, 100 and 85 °C, and under
load only selector 0 came near its target, so it alone sets the fan. While PS5SD runs and while the target
is not reached, the fan stays at 23% (236 of 1024): with FLUX.2 Klein 9B the chip ran at 88 to 95 °C.

Under Klein 9B at 1024x1024, 4 steps, one image after another:

| Target | Fan, highest | SoC, mean of the second half |
|---|---|---|
| 91 °C (the console's) | 29% | 89.8 °C |
| 90 °C, set one degree lower | 31% | 88.7 °C |
| 89 °C | 34% | 87.8 °C |
| 88 °C, for 3 minutes | 35% | 85.8 °C |
| 85 °C (Cool), for 5 minutes, through PS5SD | 37% | 83.8 °C (mean under load) |
| 91 to 80 °C at once | 96% within 2 s | (stopped: far too loud) |

A big step at once makes the console's controller drive the fan to almost full speed; one degree at a time
keeps it quiet. So `ps5/fan` (ps5sd-fan.elf) lowers the target one degree every 20 s and raises it at once.
When PS5SD closes, the console sets its own fan pattern again, and with it 91 °C; the payload ends 15 s
after PS5SD's last word. A model switch that restarts PS5SD does the same, and the new instance starts the
payload again.

## Errors and the event stream (2026-10-27)

Local Docker build of 5faaa7e with patches/sdcpp/0076 and 0077 (0.9.15 in the making), with a display, Z-Image
Turbo and SDXL Base, all through `curl` from the PC.

- Every error answer of the routes tried had the shape `{"error": {"code", "message"}}`: an unknown route,
  model, preset, job and gallery file (404), a body that is not JSON (400, not 500 as before), a wrong
  setting, link or upload name (400), the loaded model deleted (409 `in_use`), a second switch while one
  runs (409 `switching`).
- `GET /ps5sd/v1/events?job=<id>` of a Z-Image Turbo image at 768x768: loading the weights showed as two
  phases of 386 and 452 steps, then the 8 sampling steps at 4.3 s each, the 4 tiles of the decode, then the
  `job` event, and the stream ended. 55 s from the request to `completed`, the first run after a start.
- A job cancelled while it generated: a `jobs` event with `cancel_requested: true`, then its `job` event
  with the code `cancelled`; the stream ended.
- A model switch with a stream open: the stream ended 0.9 to 1.1 s after `POST models/active`, and the
  switch was not held up by it: Z-Image Turbo to SDXL Base in 10 s, back in 4 s (Z-Image loads its weights
  on its first run). A new stream opened at once after the switch.
- After a wake from rest mode over the network (Remote Play), the launch payload failed with
  `launchApp(PPSA99576)` 0x8094000a until a user was signed in on the console. A few minutes after such a
  wake without input, the console went back into rest mode.

## A model switch without stopping the server (2026-10-28)

Local Docker build of 614f078 (patches/sdcpp/0078: `sd_server_load()` loads the next model into the running
server), against 0.9.15's release build, which stopped sd-server and started it again for each switch. Five
rounds of: switch to FLUX.2 Klein 9B, one image with `lenovo_flux_klein9b` (1024x1024, 4 steps, seed 11),
switch to SDXL Base Q8_0, one SDXL image (1024x1024, its preset), then back to Z-Image Turbo. All through
the API from the PC, with an event stream open and `GET /ps5sd/v1/health` once a second.

| | 0.9.15 (restart) | 0078 (load in place) |
|---|---|---|
| Klein 9B + lenovo, from the switch's end to the image | 137.8 to 140.0 s | 138.8 to 139.0 s |
| SDXL image | 29.4 to 29.5 s | 29.4 to 29.5 s |
| Switch to Klein 9B (it loads its weights on the first image) | 3.1 to 5.2 s | 3.1 to 3.2 s |
| Switch to SDXL (`--eager-load`) | 8.7 to 10.2 s | 8.8 to 9.0 s |
| Health requests that got no answer | 19 of 862 | 0 of 893 |
| The event stream | ended at the first switch | open through all 11 switches |
| CPU heap after each Klein image | 0.55, 0.67, 0.72, 0.77, 0.72 GiB | 0.50, 0.59, 0.64, 0.58, 0.64 GiB |
| CPU heap peak | 0.94 GiB | 0.81 GiB |
| Pool free after each Klein image (the largest part) | 0.71 to 1.30 GiB | 0.78 GiB |
| Pool free after loading SDXL | 4.56 to 5.56 GiB | 4.55 to 5.55 GiB |

Every image of both series was made; nothing ran out of memory. Loading in place frees the model the same
way as the restart did (the old one first, then the new one), and the HTTP server and the job queue that
now stay take no measurable memory: the pool after each step is the same within the noise, and the CPU heap
stays lower.

With patches 0079 and 0080 on the same day: `POST /sdapi/v1/options` with `sdxl-base` answered `200 {}` after
8.3 s, once SDXL had loaded (again: at once), and a `txt2img` right after it made its image. A
`/v1/images/generations` with `"model": "z-image-turbo"` switched from SDXL and answered with the image after
34.1 s in all (the switch, Z-Image's weights, the image); one with `"model": "dall-e-3"` ran on the loaded
model. The stream's `model` events of a switch: switching, then nothing loaded, then the new model, 8.3 s
apart for SDXL and 2.8 s for Z-Image. A `POST /sdapi/v1/options` naming a broken file (4 KB of noise uploaded as a
`.gguf`) answered `500 load_failed` after 4 s, with sd.cpp's reason ("get sd version from file failed"), and
the server was back on Z-Image Turbo.

## A Close during a stalled main loop (2026-10-28)

Local Docker build of 0.9.16 with a thread that passes `sceAgcSuspendPoint()` every 100 ms
(`keep_passing_suspend_points` in `main.cpp`), and `PS5SD_TEST_STALL=60` in `env.txt`: 20 s after the start the
main loop sleeps 60 s. The title was closed with the system's Close App (ps5-mcp's `ps5_close`), Z-Image Turbo
loaded and idle.

| Case | Suspend | Then |
|---|---|---|
| Stall between two frames, no thread (`PS5SD_SUSPEND_THREAD=0`), Close 10 s in | 92 ms | a clean kill |
| Stall in a frame (drawn, not yet shown), no thread, Close 18 s in | 7786 ms (`No suspendPoint for 20sec`, `EVENT_WRITE does not finish`) | **a coredump** and a forced kill |
| Stall in a frame, with the thread, Close 14 s in | 85 ms | a clean kill |
| Stall in a frame, with the thread, Close 20 s in | 91 ms | a clean kill |

So the failure of the "Close" measurements above needs a frame in flight: a main loop that waits between
frames is suspended at once, one that stops inside a frame is not, until 25 s after its last suspend point.
The thread's suspend points let the kernel suspend the title within 0.1 s in either case. An image made
right after (Z-Image Turbo, 768x768) took as long as without the thread (54 s), and no suspend point failed.

## The open measurements, and two ends of PS5SD found with them (2026-10-28)

Local Docker builds of 0.9.17 and the 0.9.18 work, with a display, through the API from the PC. Each run after
the one before, without a restart in between; the fit hint (`POST /ps5sd/v1/app/fit`) asked before each.

**SDXL Base Q8_0 with the hires fix** (its preset: 10 steps, dpm++2m, `ays`; 1024x1024, then the second pass
at a strength of 0.5 with the `Latent` upscaler):

| Size | Time | Pool free after, the largest part | CPU heap (peak) |
|---|---|---|---|
| 1024x1024, no hires | 30 s | 5.90 GiB | 0.48 GiB (0.64) |
| to 1536x1536 | 103 s | 5.74 GiB | 0.53 GiB (0.67) |
| to 2048x2048 | 202 s | 5.74 GiB | 0.55 GiB (0.72) |
| to 2560x2560 | 7 min 6 s | 5.74 GiB | 0.58 GiB (0.76) |
| to 3072x3072 | 23 min 6 s | 5.74 GiB | 0.61 GiB (0.98) |
| to 4096x4096 | failed after 3 min 42 s: not enough memory, also on the second try | 5.74 GiB | 0.66 GiB (0.98) |

So the fit hint takes SDXL up to 3072x3072 (`mem_fit.cpp`); 4096x4096 was not tried right after a start.

**Upscale** of the 1024x1024 image to 4096x4096 (`POST /sdcpp/v1/upscale`): 62.5 s with RealESRGAN x4plus,
24.4 s with RealESRGAN x4plus anime 6B. The CPU heap rose to 0.75 GiB.

**Inpainting**, a square of 384 px (192 px at 512) in the middle painted over, strength 1:

| Model | Size | Time |
|---|---|---|
| SDXL Base, its preset (10 steps) | 1024x1024 | 52.7 s |
| SDXL Inpainting 0.1 Q8_0, its preset (25 steps, euler_a) | 1024x1024 | 121.2 s |
| SD 1.5 Inpainting Q8_0, its preset (25 steps) | 512x512 | 12.2 s |

A mask of another size than the start image fails the run ("mask and init source dimensions must match").

**A guide image with the hires fix** (SDXL Base with xinsir's Canny ControlNet, its preset: 25 steps, euler_a;
the guide the SDXL image above, Canny on the console, strength 0.6):

| Size | 0.9.17 | 0.9.18 |
|---|---|---|
| 1024x1024, no hires | 165.6 s; pool free after 2.22 GiB, CPU heap 0.86 GiB (peak 1.38) | 111 to 166 s |
| to 1536x1536 | **PS5SD ended**: `GGML_ASSERT(ggml_can_repeat(b, a))` | 369 to 371 s; CPU heap 0.88 to 1.05 GiB (peak 1.92 to 1.94) |
| to 2048x2048, after 1536 | | not enough memory, after one more try (315 s); PS5SD stays |

- The first end: the hires pass gave the ControlNet the guide at the first pass's size, which did not match
  its larger latent. `patches/sdcpp/0082` scales the guide to the hires size.
- The second end, at 2048x2048 once that ran: the CPU heap ran out ("Internal Memory is running out", peak
  2.83 GiB), and ggml's own `ggml_init` asserted (`GGML_ASSERT(ctx->mem_buffer != NULL)`), which aborts. The
  app's abort callback (`on_ggml_abort` in `main.cpp`) throws `std::bad_alloc` for that assertion, with ggml's
  C code built with `-fexceptions`, so the job fails instead; `patches/sdcpp/0083` counts ggml's
  "insufficient memory" as running out, so the run gets its one more try and says what to lower. After it, a
  guide image run at 1024x1024 ran as before.
- The fit hint has limits for a guide image of its own ("SDXL + ControlNet": up to 1536x1536); the web UI
  sends `"control": true` in Guide mode.

## An update keeps everything (2026-10-28)

`scripts/update-test.py` with the release zips of 0.5.0 to 0.9.17 and 0.9.18's build, on the console: for each
release, install it, make state through its API, update to 0.9.18, and check the state. The app's own files
(settings, presets, `model.txt`, the API key, the download queue, the gallery's names and tags) were saved
first and put back at the end.

| From | What the release made (where it has the route) | After the update |
|---|---|---|
| 0.5.0 to 0.9.4 | `tv_images` off, a saved preset of SDXL, a switch to it, the API key | all kept: the same key, the preset loaded |
| 0.9.5 to 0.9.11 | the same, and a name and a tag on a gallery image | all kept |
| 0.9.12 | the same, and the preset as the SDXL file's default | all kept |
| 0.9.13 to 0.9.17 | the same, and `image_metadata` off | all kept |

26 releases, 35 minutes, about 1.5 minutes each. Going back is not the same: an older release writes
`settings.json` in its own form, so the settings it does not know (the fan, the default presets, `image_metadata`)
are gone after it; 0.5.1 dropped them. An update after such a step back keeps what the old release kept.

## A soak test before 1.0 (2026-10-28)

0.9.18's release build, `scripts/soak-test.py`, stopped after 38 minutes (5 whole rounds and the start of a
sixth). Each round: Z-Image Turbo 1024x1024; SDXL Base, three 1024x1024 jobs queued at once and one cancelled
while it ran; FLUX.2 Klein 9B with `lenovo_flux_klein9b` at 4 steps; Wan 2.1 T2V 1.3B, 9 frames at 832x480 and
8 steps. Each model loaded into the running server (0.9.16), an event stream open all along.

- 36 jobs and 22 switches, all as expected: every switch 200 in 3 to 9 s, every job completed, the 5 that
  were cancelled on purpose within 4 s. No error and no assertion in `app.log`, and the server never stopped.
- No slower with time: each round took the same, to the second (Z-Image 89 s, SDXL 28 to 30 s, Klein 9B
  139 to 141 s, the video 87 s).
- No growing memory: the CPU heap after a request was 0.45 GiB after the first, then 0.63 to 0.66 GiB from the
  second round to the last (peak 0.87 GiB); the pool after a Klein 9B image 0.78 GiB in its largest part, each
  round.
- The download that was to run alongside did not: the catalog entry's file was on the console already, so
  the request only wrote its preset. The script now downloads, and deletes, only what the console does not
  have. Downloads while generating were measured before ("Close" above).

## The stable-diffusion.cpp of November on the console (2026-11-12)

CI's build of branch `sdcpp-november` (`9a9411b`: stable-diffusion.cpp `32d516c`, ggml `d803c23`), still
version 1.0.0, deployed with `scripts/ps5sd-app.sh`.

- The first build listed no LoRA: upstream checks each LoRA path with `fs::canonical` now, and `realpath()`
  fails on the PS5. `patches/sdcpp/0084` takes an absolute path that exists as it is then; after it,
  sd-server lists the console's 26 LoRAs.
- By hand, before the soak test: a `repeat` job of 2 on FLUX.3 Klein Q4 (2 images in the gallery, A1111's
  text with `Preset:` and `Time:`, sd.cpp's JSON as `sdcpp.generation/v1`), a cancel of a running job (`202`,
  then `cancelled`), A1111's `interrupt` and `txt2img`, the events. SDXL Canny with a guide image and the
  hires fix (768 to 1152, 12 steps) 104 s, and the result follows the guide. Wan 2.1 1.3B, 9 frames at
  832x480 and 20 steps, 160 s with the load. An image from 1.0 keeps its info (`sdcpp.image.params/v1`).
- `scripts/soak-test.py --minutes 25`: 4 rounds as in the soak test before 1.0 (below), 28 requests,
  0 failures. Health answered 1679 times with no gap, the event stream gave 1262 events and never ended.
- The times are those of 1.0: Z-Image Turbo 88 s, SDXL Base 28 to 30 s, Klein 9B with
  `lenovo_flux_klein9b` 136 s (139 to 141 s before), the video 86 to 88 s. Every switch 0 to 9 s.
- Memory: the CPU heap after a request was 0.50 GiB after the first, then 0.59 to 0.73 GiB, and the same in
  the last two rounds (before: 0.63 to 0.66 GiB). Its peak was 1.19 GiB (before 0.87). After a Klein 9B image
  the pool's largest part was 0.88 GiB each round (before 0.78).
- New in `app.log`, without effect: `model catalog: ... current_path` at each load (upstream's model
  catalog looks for a relative `models` directory; its routes are not registered), and upstream's probe
  turns direct conv2d and conv3d off on Vulkan0 ("probe output check failed").

## Faster loading and fewer steps (2026-11-13)

Local Docker builds of branch `speed` (1.1.1 with `patches/sdcpp/0085` and the shader cache folder), FW 13.00.
Each time is a request's `generate_image` from `app.log`, 1024x1024 unless named, the prompt
`a lighthouse on a cliff at dusk, ...` with seed 42. "Warm" is the second request on a loaded model.

### Reading a model file

`PS5SD_READTEST` in `env.txt` (`read_test` in `main.cpp`) read 500 MB parts of a model file that had not
been read since the console started, with `pread()`:

| Threads | Block | Into | MB/s |
|---|---|---|---|
| 1 | 8 MiB | the heap | 1698 |
| 1 | 8 MiB | a pinned Vulkan host buffer | 1646 |
| 1 | 1 MiB | the Vulkan buffer | 737 |
| 4 | 8 MiB | the heap | 294 |
| 4 | 8 MiB | the Vulkan buffer | 442 |
| 8 | 8 MiB | the Vulkan buffer | 198 |
| 4 | 64 MiB | the Vulkan buffer | 173 |

- One thread with large reads is fast. Reads from several threads at once are many times slower, and where
  the data goes makes no difference.
- sd.cpp's loader read with `std::ifstream` from 11 threads: about 320 MB/s (FLUX.3 Klein's 3.5 GB in
  10 s, its text encoder's 2.5 GB in 7.8 s). With one thread and the same `std::ifstream` it was about
  100 MB/s: `std::ifstream` splits a large read into small ones. Threads that took turns reading (a mutex)
  came to about 100 MB/s too.
- `patches/sdcpp/0085`: on the PS5 one thread reads, with `pread()` of up to 8 MiB, in the order the tensors
  lie in the file. Each file now loads at 1.4 to 2.7 GB/s.

| | 1.1.1 | With `0085` |
|---|---|---|
| Z-Image Turbo, the weights | 16.0 s | 4.8 s |
| Z-Image Turbo, the first image after a start | 87 s | 76 s |
| FLUX.3 Klein Q4, the weights | 19.2 s | 3.9 s |
| FLUX.3 Klein Q4, the first image after a start | 134 s | 118 s |
| FLUX.2 Klein 9B, the first image after a start, 4 steps | 102 s (0.9.6) | 55 s |
| A switch to `sdxl-base` (`--eager-load`) | 9.1 s | 4.4 s |
| A switch to `sdxl-full` (converted to Q8_0 while it loads) | 17.7 s (0.9.2) | 9.8 s |

The images are the same, pixel for pixel. `sdxl-full` converts its f16 weights on the one thread now, and
its switch is faster all the same.

### Spectrum and the other caches

stable-diffusion.cpp's cache modes, set per request (`cache_mode`):

| Model, steps | None | `cache-dit` | `dbcache` | `taylorseer` | `spectrum` |
|---|---|---|---|---|---|
| FLUX.3 Klein Q4, 16 | 114.1 s | 66.9 s | 66.8 s | 67.0 s | 73.4 s |
| FLUX.3 Klein Q6, 16, 896x896 | 93.1 s | | | | 59.1 s |
| Z-Image Turbo, 8 | 70.9 s | 70.8 s | | 70.9 s | 54.6 s |
| Wan 2.1 1.3B, 20, 9 frames at 832x480 | 140 s (sampling 121 s) | 110 s | | | 86 s (sampling 67 s) |
| FLUX.2 Klein 9B, 8 with dpm2 | about 157 s | | | | 144 s |

- `spectrum` keeps the picture: the same composition as without a cache, and the text of
  `a neon sign that says 'PS5SD'` stays right on FLUX.3 Klein and Z-Image. It skipped 6 of 16 steps on FLUX.3
  Klein, 2 of 8 on Z-Image and 9 of 20 on Wan. It computes the first four steps in full, so a run of 4 steps
  (CausVid, DMD2, Klein 4B) is not changed.
- `cache-dit`, `dbcache` and `taylorseer` change the composition on FLUX.3 Klein, and `cache-dit` broke the
  sign's text ("PS≈SD"). On Z-Image's 8 steps they skip nothing.
- On Klein 9B with dpm2 Spectrum saves too little to be worth a change (157 s is the first image less its
  6.6 s load).
- The catalog's FLUX.3 Klein (Q4_K, Q6_K), Z-Image Turbo and both Wan 2.1 presets have `--cache-mode
  spectrum` now. sd-server takes it as the default of every request, the A1111 route's too (`txt2img` on
  Z-Image skipped 2 of 8 steps), and `"cache_mode": "disabled"` in a request turns it off (114.3 s again).
  At its start the title gave the five presets that 1.1.1 had written the new text.
- Both together, FLUX.3 Klein Q4 from its preset: the first image after a start 77.6 s (1.1.1: 133.9 s), the
  next ones 73.5 s (114.1 s).

### Smaller findings

- **Shader cache.** Mesa kept no shader cache: the title has a `HOME` of its own, which the app does not
  overwrite, and `/data/PS5SD/.cache` never appeared. With `MESA_SHADER_CACHE_DIR=/data/PS5SD/.cache/mesa`
  it does (about 350 KB of shaders after five models). The first Z-Image image after a start took 77.0 s with
  an empty cache and 75.8 s with a full one: ACO compiles fast, so it saves about a second a start.
- **No integer dot products.** ggml-vulkan reports `int dot: 0`. PS5_Mesa takes the GPU's traits from GFX1013,
  where `v_dot4` does not compute (`radv_ps5_winsys.c`), so ggml's quantized matrix path with 8-bit dot
  products is not there to turn on.
- **Direct convolution stays off.** With `--conv-direct on` SDXL Base took 25.9 s to sample instead of 24.1 s
  and 3.96 s to decode instead of 3.45 s. sd.cpp's probe turns it off by itself.
- **Polling too fast.** A client that asked for its job's state every 0.5 s found the title refusing new
  connections for about two minutes, several times in an hour (`Connection timed out` on the PC). At one
  request every 2 s, as the soak test asks, it did not happen.

## Spectrum from the fourth step, Klein 9B's samplers, Krea 2 (2026-11-17)

The 1.2.1 release build, FW 13.00, 1024x1024, CFG 1. Each time is `generate_image` from `app.log`, on a
loaded model. Two prompts: the lighthouse of the section before (seed 42), and
`close-up portrait photo of an old fisherman ... holding a white coffee mug that says HARBOR ...` (seed 7),
for faces, hands and text.

### Spectrum from the fourth step

FLUX.3 Klein Q4, 16 steps with Euler, `cache_option` per request:

| Spectrum | Skipped | Sampling | Image | Difference to no cache, lighthouse / portrait |
|---|---|---|---|---|
| none | 0 | 109.2 s | 114.5 s | |
| `warmup=4` (sd.cpp's default, the 1.2.x presets) | 6 of 16 | 68.5 s | 73.9 s | 3.1 / 3.0 |
| `warmup=3` | 7 of 16 | 61.7 s | 67.1 s | 4.7 / 3.7 |
| `window=3` | 7 of 16 | 61.8 s | 67.2 s | 4.5 / |
| `warmup=2` | 8 of 16 | 54.8 s | 60.1 s | 5.6 / 8.0 |
| `warmup=3,window=3` | 8 of 16 | 54.8 s | 60.1 s | 6.1 / |

- The difference is the mean of the pixels' differences (0 to 255) to the image without a cache.
- `warmup=3` keeps the picture: the same composition, the same hands, the sign and the mug's text right.
- `warmup=2` kept the lighthouse but moved the portrait's hands and mug. Not used.
- The FLUX.3 Klein presets (Q4_K and Q6_K) have `--cache-option warmup=3` now.

### The VAE in larger tiles

FLUX.3 Klein's VAE (the FLUX.2 VAE) at 1024x1024: 5.40 s in 512 px tiles, 5.08 s in 768 px tiles. With
1024 px tiles or none the decode ran out of memory (5.2 GiB free after an image) and sd.cpp decoded it in
tiles after all (5.7 s). Not worth a change.

### FLUX.2 Klein 9B: sampler and steps

The portrait prompt, Klein 9B Q4_0:

| Sampler, steps | Image |
|---|---|
| dpm2, 8 (the catalog's preset; two model passes a step) | 165.3 s |
| Euler, 4 | 48.2 s |
| Euler, 6 | 69.4 s |
| Euler, 8 | 90.8 s |

All four are good pictures with the text right. dpm2 at 8 steps holds the mug a little more naturally; Euler
at 4 steps has the same detail in the face and beard.

### Krea 2 Turbo

realrebelai's `Krea-2-Turbo-Q4_K_M.gguf` (7.22 GB) with the Qwen3-VL 4B text encoder and the Wan 2.1 VAE that
the catalog already has (stable-diffusion.cpp supports Krea 2 since `8caa3f9`):

| Steps | Image | |
|---|---|---|
| 8, Euler | 174.6 s | 19.6 s a step, the decode 8.7 s; a good photo, the sign reads "PS9SD" |
| 8, Spectrum `warmup=3` | 126.8 s | 2 of 8 skipped, the same composition |
| 4, Euler | 87.6 s | darker and less detail |

- It fits: after an image 1.89 GiB were free in the largest part.
- Krea 2's licence (Krea 2 Community License) asks everyone who deploys the model for a content filter
  (section 4.2). PS5SD has none. So it is not in the catalog; `docs/MODELS.md` says how to set it up.
- The preset from `docs/MODELS.md`, with the model in `/data/PS5SD/models` itself: 173.9 s. The Models tab
  shows it once, as the preset.

### Where a FLUX.3 step goes

`GGML_VK_PERF_LOGGER=1` in `env.txt` times every GPU operation. It made a step about a hundred times
slower, so only the first 30 blocks of one step were measured (4.7 s of GPU time). It also made sd.cpp's
flash attention probe run out of its time budget (`flash attention auto: Vulkan0 -> off (probe time budget
exhausted)`), so this run computed the attention the plain way:

| Operation | Share |
|---|---|
| The model's linear layers (`MUL_MAT q4_K`) | 67.0% |
| Attention: `Q·K` and `·V` in f32 | 17.5% |
| Attention: `SOFT_MAX` | 4.4% |
| Attention: `SCALE` | 4.2% |
| Copies, norms, the rest | 6.9% |

- The linear layers ran at 5.4 to 9.8 TFLOPS, the attention's products at 5.6 to 7.5 (the GPU's peak is about
  10 in f32 and 20 in f16).
- In a normal run the probe turns flash attention on, and a debug build showed every attention of the run
  taking it: FLUX.3 Klein's at 4176 and 4096 tokens, its text encoder's and the VAE's. By the probe it takes
  about 57% of the plain way's time, so the attention is about a sixth of a step, and the linear layers about
  three quarters.
- The linear layer with `k=9216` (the MLP's output layer, `mlp_out`) ran at 5.4 TFLOPS,
  the others at 9.6 to 9.8. That one is the place where a faster matrix multiplication would show.

### The gallery as one ZIP

`GET /ps5sd/v1/gallery/archive` on a build with `patches/sdcpp/0086`: the console's gallery, 483 files and
46 parameter texts, 1.06 GB, came in 23.9 s (44 MB/s over the network) as one ZIP that `unzip -t` and
Python's `zipfile` read without errors; a file from it was the same, byte for byte, as over FTP. A `POST`
with three names, a key in the cookie, and names that are not the gallery's (`../etc/passwd`: 404) answered
as `docs/API.md` says.

The web UI in headless Chrome, on the same build: **Download all** saved the 1.06 GB ZIP in 24.4 s, three
selected images came as a ZIP of three, one selected image as the file itself, and the page stayed as it
was. With the API key on, after the page's login, the three selected came as a ZIP too (a form `POST` with
only the cookie).

## Larger matrix tiles (2026-11-17)

ggml-vulkan computes a matrix product in tiles of 32×32, 64×64 or 128×128. On AMD without cooperative matrices
it leaves the large tile out, so on the PS5 every large product ran in 64×64 tiles. That is why FLUX.3 Klein's
`mlp_out` (`k=9216`) was slow. `patches/ggml/0003` turns the large tile on, on 1.3.0's build.

FLUX.3 Klein Q4, 1024x1024, 4 steps without a cache, the sampling of the second image after a start (the first
is about 2.7 s slower). Tile and threads per tile:

| Tile | Sampling |
|---|---|
| 64×64, 128 (1.3.0) | 27.37 s |
| 128×128, 128 (ggml's large tile) | 22.94 s |
| 128×128, 256 | 23.27 s |
| 128×256, 256 | 22.79 s |
| 256×128, 256 | 22.63 s |

At 8 steps 256×128 took 45.2 s, 128×128 45.7 s (twice each). On Klein 9B 256×128 was 3% faster than 128×128,
on SDXL 2% slower. The patch keeps ggml's 128×128.

The large tile made Z-Image and SDXL slower at first. A product of a layer that wants f32 precision accumulates
in f32 (Z-Image's and SDXL's feed-forward outputs, `matmul_quant_f32`). With twice the registers, such a product
took about four times as long in the large tile. Z-Image Turbo, 8 steps without a cache, and SDXL Base, the
sampling of the second image:

| Large tile for | Z-Image | SDXL |
|---|---|---|
| nothing (1.3.0) | 65.73 s | 24.13 s |
| every product | 78.76 s | 28.08 s |
| only the f32-accumulating products | 92.90 s | 30.07 s |
| only the f16-accumulating products (the patch) | 57.70 s | 23.16 s |

The catalog's presets, 1.3.0 against 1.3.0 with the patch, the second image after a start (the first in
brackets):

| Preset | 1.3.0 | With the patch |
|---|---|---|
| FLUX.3 Klein Q4, 1024x1024, Spectrum | 66.7 s (70.8) | 56.1 s (60.4) |
| FLUX.3 Klein Q6, 896x896, Spectrum | | 45.0 s (50.2) |
| FLUX.2 Klein 9B, dpm2 at 8 steps | 165.3 s | 136.8 s (144.1) |
| FLUX.2 Klein 4B Q8_0, 4 steps | 25.3 s (30.4) | 21.9 s (27.0) |
| Z-Image Turbo, Spectrum | 54.7 s (59.6) | 48.4 s (53.2) |
| SDXL Base Q8_0 | 27.9 s | 26.8 s (26.9) |
| Wan 2.1 1.3B, 9 frames at 832x480, Spectrum | 83.7 s (88.2) | 80.1 s (84.7) |

- The images of FLUX.3 Klein, Klein 9B, Klein 4B and Z-Image are the same, pixel for pixel: the tile changes how
  the work is split, not the order of the sums. SDXL's differs in small details (a mean of 1.5 of 255; 2.5% of
  the pixels by more than 8): some of its convolutions have a `k` that is no multiple of 128 (2880, for one),
  which the large tile computes with the shader for unaligned sizes. The video was not compared.
- Klein 9B at 4 steps with Euler: 43.0 s of sampling before, 35.3 s with the patch; about 40 s an image.
- Wan's sampling took 62.5 s instead of 67.2, its VAE decode 16.3 s instead of 15.0.
- The memory is the same: after a Klein 9B image the largest free part was 1.18 GiB.

## Reference pictures for Edit (2026-11-18)

The 1.3.1 release build. Pictures through `POST /sdcpp/v1/img_gen` with `ref_images`, 1024x1024, each model's
catalog preset (FLUX.3 Klein: 16 steps with Spectrum; Klein 4B: 4 steps; Klein 9B: Euler at 4 steps). The
character: a goblin made by FLUX.3 Klein. The pose: an OpenPose skeleton drawn on black, or a wooden mannequin
made by FLUX.3 Klein.

FLUX.3 Klein takes a reference: sd.cpp uses its `flux2` preset, and the goblin came out the same in a new
scene. The web UI offers the reference for FLUX.2 only.

sd.cpp scales a reference to the area of the output before the VAE (`resize_before_vae`). The web UI sends the
start picture at the output's size. FLUX.3 Klein, one reference:

| Reference | Time | A real step |
|---|---|---|
| none | 56 to 60 s | 5.6 s |
| 1024x1024 | 143.6 s | 14.9 s |
| 512x512 | 142.8 s | 14.9 s |
| 512x512, `"ref_image_args": "resize_before_vae=false"` | 75.3 s | 7.7 s |

The 512 one kept at its size gave the same goblin, as sharp as with 1024.

Two references (512x512, kept at their size):

| Model | References | Time | Pool after, largest part |
|---|---|---|---|
| FLUX.3 Klein | goblin, skeleton | 99.5 s | 4.42 GiB |
| FLUX.3 Klein | goblin, mannequin | 95.3 s | 4.42 GiB |
| Klein 4B | goblin, skeleton | 33.7 s | 3.07 GiB |
| Klein 4B | goblin, mannequin | 38.6 s | 3.70 GiB |
| Klein 4B | goblin, a lighthouse scene | 33.6 s | 3.70 GiB |
| Klein 4B | goblin, mannequin, both 1024x1024 and scaled | 82.6 s | 3.70 GiB |
| Klein 9B | goblin, skeleton | 68.5 s | 1.33 GiB |

- **The pose did not come over.** No model took the pose from the second picture: not from the skeleton, not
  from the mannequin, not with the pose picture first, not at 1024. Each one drew the goblin as he stood in
  his own picture. Only a prompt that said the pose in words ("right arm raised high, legs apart") raised the arm.
- **A scene did.** "The goblin from image 1 stands on the cliff in front of the lighthouse from image 2"
  put him there and kept the scene, its light and its sign.

## The reference's size, storage and USB copies (2026-11-19)

The 1.3.1 release build for the reference sizes; the 1.4.0 build (patches 0087 and 0088, the app's storage
and copy routes) for the rest.

### How large a reference is sent

One reference, the lighthouse at dusk, and "the same lighthouse in winter … keep the purple sign", seed 21,
1024x1024. "768" and "512": the reference at that size with `"ref_image_args": "resize_before_vae=false"`;
"1024": as the web UI sent it up to 1.3.1, which sd.cpp scales to the output's area.

| Model | 1024 | 768 | 512 |
|---|---|---|---|
| FLUX.2 Klein 4B | 52.4 s | 35.9 s | 27.4 s |
| FLUX.2 Klein 9B, Euler at 4 steps | 94.6 s | 63.9 s | 50.8 s |
| FLUX.3 Klein Q4 | 148.2 s | 101.6 s | 75.6 s |

- Each one kept the sign and the scene. At 768 and 512 the scene sits a little differently than in the
  reference (moved and scaled by a few per cent); at 1024 it stays in place.
- The web UI now sends 768: about a third faster, with the layout close to the reference.
- In the web UI, Klein 4B with two references of 768 (the goblin and the lighthouse) took 51.1 s.

### The free space

- The title's own `statvfs` answers 64 GiB with 16 GiB free, for `/data` and for every USB drive alike.
  `statfs` is in no module the title loads (`build-app.sh` warns), so it would be null at run time.
- ftpsrv's `AVBL` gives the real numbers: `/data` 88.1 GB free, usb0 15.4 GB, usb2 447.6 GB. The app asks it
  (`ftp_free_space`), for `GET /ps5sd/v1/app/storage` and before a download. The answer took 43 ms.
- A drive is told from an empty mount point by `st_dev`: `/mnt/usb0` to `usb2` held drives and differ from
  `/mnt`, `usb3` to `usb7` do not.
- A download of 4.9 MB went through with the check, in 1.5 s.

### Copies on a USB drive

- To an exFAT stick at usb0, through ftpsrv: 3 files (6.7 MB), then 43 files (79 MB, the 3 already there
  skipped) in about 6 s. A copy was the same as the gallery's file, byte for byte.
- With `usb_copy` set to usb0, a new 512x512 image was on the stick right after its job.

### The page at start

A cold load of the web UI asks once each for `/ps5sd/v1/app/settings` (was three times), the gallery list
and the gallery's labels (were twice with the gallery as the last tab), and for the icon and the manifest.
No `favicon.ico` 404 any more.

## The gallery viewer with images of 1.0 and 1.1 (2026-11-19)

The 1.4.1 release build, the web UI in Chrome on a PC, Klein 9B loaded.

- An image of 1.0 (2026-10-28, Z-Image Turbo, the old generation info) and one of 1.1 (2026-11-14, Z-Image
  Turbo, `sdcpp.generation/v1`): the viewer showed the prompt, the preset, the model, the time, the size, the
  steps, CFG, the sampler and the seed of each.
- **Use all** switched to Z-Image Turbo and put the prompt, steps, seed, sampler, scheduler (`default` for the
  old image, `discrete` for the new), CFG and size into the Create tab, for both.

## Z-Image's Union ControlNet and ADetailer (2026-11-19)

The 1.4.1 release build for the ControlNet; a 1.5.0 build (with a patch that made ADetailer a request's
choice, since taken out again) for ADetailer.

### Z-Image Turbo with the Union ControlNet

Z-Image Turbo Q4_K, Qwen3-4B Q4_K_M, the FLUX.1 VAE and alibaba-pai's Z-Image-Turbo-Fun-Controlnet-Union 2.1
(2602, 8 steps) in Q8_0 (3.57 GB), 1024x1024, 8 steps of euler at CFG 1. The guide: an OpenPose skeleton on
black, one arm raised high, the other hand on the hip, the legs apart.

| Preset | Strength | Prompt | Time | Pose |
|---|---|---|---|---|
| no VAE tiles, no Spectrum | 0.7 | a goblin, waving, one hand on his hip | 118.0 s | yes |
| no VAE tiles, Spectrum | 0.7 | the same | 94.2 s | yes, the same picture |
| no VAE tiles, Spectrum | 0.7 | a knight on a castle wall (no pose named) | 81.3 s | no: arms down |
| no VAE tiles, Spectrum | 0.9 | the same | 79.2 s | yes |
| no VAE tiles, Spectrum | 1.0 | the same | 79.3 s | yes, flat colours |

- The weights: 9.6 GB (the ControlNet 3.4 GB of it). Free after loading: 10.6 GiB (sd.cpp loads them as they
  are used); after an image: 2.4 to 2.7 GiB, the largest part.
- A step took 11.7 s of which the GPU worked 9.6 s; without the ControlNet a step takes about 5.5 s. The 15
  control layers run in every step.
- The VAE decode of 1024x1024 did not fit without tiles and ran again in 512 px tiles by itself.
- The catalog's preset uses Spectrum and no VAE tiles; the web UI starts the strength at 0.9 for it.
- A pose and a character (issue 13) in two steps: the knight at 0.9 above as image 1, a goblin made by Klein
  4B (standing, arms down, grey background) as image 2, both 768x768, on Klein 4B (4 steps,
  `resize_before_vae=false`): "Replace the knight in image 1 with the goblin from image 2, in the same pose.
  Keep the castle wall and the sky of image 1." The goblin stood on the wall with one arm raised and the
  legs apart; with the pose named in the prompt too, the other hand also went to the hip. 50.7 and 51.0 s.

### ADetailer

SDXL Base Q8_0, 1024x1024, 10 steps of dpm++2m (ays), the detector igytikh/face-yolov8m-safetensors
(YOLOv8m, 52 MB), loaded with `--ad-model`.

- It ran: finding the faces took 0.3 s; four faces at a cafe table took about 5 s each, thirteen small
  faces of a wedding party about 60 s in all.
- The faces came out worse, not better. Large ones got seams and a blurred, doubled face; small ones
  (20 to 27 px) were smeared at the default strength of 0.4 and became blocks of pixels at 0.6 (20 steps of
  euler_a, karras). 20 steps or karras at 0.4 did not help.
- So PS5SD does not offer it yet. The cause is not known: sd.cpp's ADetailer on the PS5's Vulkan, the SDXL
  VAE's tiles, or the inpainting of a crop.

### The upstream speed work

The 1.5.0 build. Z-Image Turbo Q4_K, 1024x1024, 8 steps, the second image after a start (the first takes
about 5 s more).

| `env.txt` | Time |
|---|---|
| nothing (the default) | 49.0 s |
| `GGML_VK_ASYNC_USE_TRANSFER_QUEUE=0` | 48.9 s, the same image |
| `GGML_VK_ASYNC_USE_TRANSFER_QUEUE=1` | 48.9 s, the same image |
| `GGML_VK_DISABLE_FUSION=1` | 49.8 s, an image that differs in small details |

- The work of upstream's #2251, #2252, #2245, #2250 and #2211 is in since 1.1.0 and on by default. Graph
  fusion saves about 0.8 s of 49 here; the transfer queue makes no difference on the PS5.
- #2265 (Z-Image fusions, BF16 GEMM) changed only CUDA code.
- Direct convolution: sd.cpp's start probe turns it off on the PS5 for 2D and 3D ("probe output check
  failed"), so the SDXL UNet, the VAEs and Wan keep im2col.
- Flash attention: the probe picks it (0.74 ms against 1.32 ms), as PS5SD sets it anyway.

## The web UI of 1.6.0 (2026-11-19)

A 1.6.0 build, the web UI in headless Chrome at 1440x900, SDXL Base 1.0 (Q8_0), fast (25 steps, euler_a).

- **Wildcards**: `a {red|blue|green} sports car on a mountain road, photo` with a count of 2 at 768x768 made
  two jobs with one image each, a blue car and a green one, in 54 s. The history kept the prompt with the
  braces once.
- **The result's row**: Download, Run again, Upscale, Edit, ⋯ and Delete on one line at 1440 px.
- **Favourites**: the star in the viewer and on the tile, the filter with one file, the star taken off
  again; `gallery/labels` kept `"fav": true` and then nothing.
- **Extend**: 256 px on the right of a picture. "Only the masked area" first took the usual 32 px of the
  picture next to the mask, and the model drew a scene of its own there (another car, other mountains).
  With as much of the picture as the new part is wide, it went on with the road and the forest; a seam
  stays faintly visible with SDXL Base. 48 s for 576x1792, the result put back and saved as one file.

## The slideshow on the TV (2026-11-19)

A 1.7.0 build, driven with a virtual DualSense (RemoteEye) on FW 13.00.

- **Open and close**: Triangle opens the slideshow on the newest of 573 pictures, Circle goes back. With
  `tv_images` off the dashboard says why there is none, and Triangle does nothing.
- **Steps**: Right and Left step one picture a press. Held while nothing runs, Right went 13 pictures in
  3 s, the stick 8 in 2 s. While FLUX.2 Klein 9B decoded, a frame took long enough that a 4 s hold went
  2 pictures.
- **Options**: 5 s a picture with a line along the bottom; again, and it stops.
- **A job**: its step showed in the top right corner, and the new picture took the newest's place when it
  ended (SDXL Base, 768x768).
- **The PS menu**: the pad keeps the system's bit on its last sample until a button changes, so the first
  sample after the menu is a new press. The first build took it for a button still down and dropped it:
  Triangle right after the menu did nothing. Now only what was down under the menu stays down. Closing the
  menu with Circle does not close the slideshow.
- **Memory**: FLUX.2 Klein 9B with its two LoRAs made a 1024x1024 image while the slideshow stepped
  through 17 pictures: the CPU heap was 0.55 GiB after the request, and its peak stayed at 0.81 GiB,
  where an SDXL run before had put it.

## MOSS-Image, LoRA info and the fan (2026-11-21)

A 1.8.0 build (local Docker), FW 13.00, `curl` and headless Chrome from the PC.

**MOSS-Image.** Both catalog entries downloaded through the app at about 78 MB/s (12.3 GB). The A1111 route,
1024x1024, Euler, the discrete schedule with MOSS-Image's shift of 5:

| Model | Steps, CFG | Time | Free after |
|---|---|---|---|
| MOSS-Image 4-step (Q4_0), Qwen3.5 9B Q4_K_M, FLUX.2 VAE | 4, CFG 1 | 37.8 s (first after the switch), 31.6 s | 2.19 GiB in one block; CPU heap peak 0.67 GiB |
| MOSS-Image SFT (Q4_K), the same | 20, CFG 3 | 274.5 s and 275.6 s, 13.2 s a step | 2.12 to 2.25 GiB; CPU heap peak 0.73 GiB |

Both wrote the printed title "RUFOUS HUMMINGBIRD" of a botanical prompt correctly. The 4-step picture is
more saturated, the SFT one more natural in light and colour. OpenMOSS's 50 steps would take about 11 minutes
with the SFT model, so its preset has 20.

**LoRA info.** `POST loras/lookup/<path>`, each a new file:

| LoRA | Size | Time | Answer |
|---|---|---|---|
| pixel-art-xl | 171 MB | 3.9 s | found by its SHA-256: Pixel Art XL v1.0, SDXL 1.0, six pictures, a 37 KB preview |
| FLUX.2-Klein-iPhone | 652 MB | 10.7 s | found, Flux.2 Klein 9B-base, a preview |
| the same again | | 0.5 s | asks Civitai for the version it found; no hash |
| a LoRA trained at home | 46 MB | 1.0 s | 404 `not_found`, kept as `"lookup": "not_found"` |

Most of the time is the hash, about 70 MB/s. In the web UI, a search for "perfect eyes" at SDXL 1.0 gave 20
results; Download of Perfect Eyes XL (39 MB) put it into the loras folder, and its lookup ran by itself when
the download ended: the trigger words "green eyes, blue eyes, brown eyes, perfecteyes", a preview. On the
Create tab, typing "perfect" found it among 27 LoRAs, and **Add trigger words** put the words at the end of
the prompt. Deleting it removed its info file and preview too. No script error at 1440 px or at 390 px, and
the page was not wider than a phone.

**The fan.** After a boot the console's target (selector 0) was 50 °C, not 91 °C, most likely left by another
payload; launching a title did not put 91 °C back. PS5SD's payload took 50 °C as the stock target
and never goes over it, so Manual 87 °C became 50 °C, and the fan ran at 67% at 67 °C under load. Now a
target under 70 °C counts as such a leftover and the stock target is 91 °C: the payload went to 91 °C and
then down to 87 °C one degree every 20 s, and Quiet put 91 °C back and ended. Manual 87 °C again started from
91 °C.

**The fan modes, measured again.** The web UI now draws each mode as the highest temperature it holds, with
these numbers under the chart. FLUX.2 Klein 9B (the catalog's), 1024x1024, 4 steps, Euler, one image after another over the
A1111 route, 6 minutes per mode in a row (Quiet, Balanced, Cool), the readings every 2 s, the second 3 minutes
of each:

| Mode | Target | Images in 6 min | Chip, mean | Chip, highest | Fan, mean | Fan, highest | Power |
|---|---|---|---|---|---|---|---|
| Quiet | 91 °C (the console's own) | 8 | 84.5 °C | 91 °C | 28% | 30% | 101 W |
| Balanced | 88 °C | 9 | 83.0 °C | 88 °C | 30% | 33% | 100 W |
| Cool | 85 °C | 9 | 81.5 °C | 89 °C | 32% | 35% | 99 W |

In Cool the chip went over 85 °C for 2 to 6 s at a time, most often in the first minute while the target still
came down; 89 °C was a single reading. Quiet's mean is 5 °C under that of the
same load on 2026-10-24 (89.8 °C); these readings do not say why.

## Prompt collections (2026-11-22)

A 1.8.1 build (local Docker), FW 13.00, `curl`, Python and headless Chrome from the PC.

**The routes.** Two collections made over the API, then `POST prompts/expand` with
`__lora__, portrait of __people__, __light__, {red|blue} coat, __nope__`, a count of 6 and a LoRA whose info
has trigger words: each item had the LoRA's words at the front, its own entries and colour, and `__nope__` as
typed and listed in `unknown`. The same seed gave the same items. A prompt of only `__people__` took an
entry's negative prompt before the typed one. `<lora:NAME:0.7>` in the prompt gave its words without a
`lora` field. A name that is taken: 409; `lora`: 400; a count of 101: 400. 15 checks, all passed.

| Request | Time |
|---|---|
| `POST prompts/expand`, 1 item, a collection of 2000 entries | 10 ms (median of 5) |
| the same, 100 items | 10 ms |
| `GET promptbooks` with those 2000 entries | 13 ms, 124 KB |

**An image with its template.** FLUX.2 Klein 9B at 768x768, 4 steps, through `img_gen` with `template` and
an empty `negative_template`: 30 s, and its parameters had `Template: "portrait of __people__, __light__,
photo", Negative Template: ""` and the same in the `ps5sd` JSON. A template that is a number: 400.

**The web UI.** In Chrome against the console: the hint under the prompt named both collections with their
counts; Save prompt put the prompt into a new collection, and refused the name `lora`; a run of 2 images at
1024x1024 and 4 steps picked different entries, and each image had the template; Use all in the gallery put
the template back into the prompt and kept the loaded model. No script error; at 390 px the page was not
wider than the phone. The test's images, collections and history entries were deleted afterwards.

## Trigger words as a list (2026-11-22)

A 1.8.2 build (local Docker), FW 13.00, Python and headless Chrome from the PC. The test LoRA's info file was
saved over FTP first and put back afterwards.

**The routes.** A LoRA whose info had only `activation text: instapic` read as one chip, on, mode `all`.
`POST loras/info` with three words (one off) and a fourth that differed only in case kept three, wrote
`activation text` as all three joined, and `GET loras` listed them. A mode `many` or a count of 21: 400. In
mode `one`, `POST prompts/expand` with a count of 30 gave each item one of the two words that were on, both
over the 30, never the one that was off. An override `trigger_mode: all` in the request gave both. In mode
`some` with a count of 2 of four words, each item had two, in list order, and they varied.
`__lora:v3_FLUX_klein__` found the LoRA by its file name in another case; `__lora:nope__` stayed and was
listed as `lora:nope`. `__lora__` left out the LoRA a `__lora:NAME__` of the same prompt named. The 1.8.0
field `trigger` still set the list. 14 checks, all passed.

**The web UI.** In Chrome against the console: the LoRA picked on the Create tab showed its three words as
chips; turning one off and the mode to One at random were on the console a second later. The button then
read **Add __lora:V3_flux_klein__** and put the placeholder at the cursor, and the hint said "one of 2". A run
of 2 images (FLUX.2 Klein 9B, 1024x1024, 4 steps) put `instapic` into one prompt and `film grain` into the
other, and each image kept the template. No script error; at 390 px the page was not wider than the phone.


## Random prompts and the fan chart (2026-11-22)

FW 13.00. The fan readings come from a 1.8.2 build while the user made FLUX.2 Klein 9B images with Manual
87 °C, read through `GET /ps5sd/v1/app/console` from the PC. The rest is a 1.8.3 build (local Docker), with
Python and headless Chrome from the PC.

**Random prompt.** `POST prompts/expand` with `books` naming 3 of the user's collections (64, 10 and 11
entries) and a count of 100: each item's template was an entry of them, every placeholder was expanded, and
the items came 70, 17 and 13 from them. 34 ms for the 100. The same seed gave the same items, a name without a
collection was in `unknown`, and six bad bodies were a 400. With all 65 collections and one item: 24 ms (median
of 5). 16 checks, all passed. In the web UI, with two test collections ticked, the note under the prompt said
"one of 4 entries of t183a and t183b" and the prompt box was off. The image took an entry of them, not the
typed prompt, and Use all gave that entry back and turned the switch off. No script error.

**The fan chart.** The readings a second apart show that the fan does not follow the chip's reading. In one
2-minute window under load the chip read 70 to 92 °C while the fan stayed at 29 to 31%. In another the chip
read 54 to 88 °C (74 °C on average, up to 16 °C apart from one second to the next) while the fan was at 23 to
32%. The 1.8.0 chart drew each mode as a fan line (23% up to the highest temperature, then straight up), and
the readings lay off it, at 30% far under the target. So 1.8.3 draws the chip and the fan over the last
2 minutes, with the mode's highest temperature as a line.


## Files made for ComfyUI (2026-11-22)

FW 13.00, a 1.8.4 build (local Docker), driven with Python from the PC (issue 25). The console's model library
had two ComfyUI INT8 files beside the GGUFs: a pruned FLUX.3 Klein (`flux3Klein_klein_pruned_int8`, 5.83 GB)
and an INT8 Qwen3-VL text encoder (`flux3Klein_klein_txt_3299383`, 4.86 GB), both with `.comfy_quant` tensors.
Downloaded for the test: BFL's `flux-2-klein-4b-fp8.safetensors` (FP8 with `_quantization_metadata`, 4.07 GB)
and Bedovyy's `flux-2-klein-4b_learned_int8mixed_tensorwise.safetensors` (INT8 with `.comfy_quant`, 4.07 GB).

**INT8.** A preset of FLUX.3 Klein Q4_K with the INT8 text encoder loaded (2.5 s for the encoder's tensors),
and the title ended as the text encoder ran: SIGBUS (signal 0xa in the kernel log), twice in a row. The PS5's
GPU has no INT8 dot product (`int dot: 0`), so sd.cpp runs these layers on the CPU, and that is where it
ends. ComfyUI INT8, W4A4 and W4A8 count as "cannot run" since, and a switch to them is refused with
`model_format`; on the 1.8.4 build that was so for both INT8 presets and for the INT8 Klein 4B.

**An unknown layout.** The pruned FLUX.3 Klein did not load at all: sd.cpp said "get sd version from file
failed". Its tensor names are BFL's own (`txt_mode_blocks.0.qkv`), and sd.cpp tells FLUX.3 by
`txt_mode_blocks.0.q_proj`. The load error says this in words since.

**FP8.** FLUX.2 Klein 4B at 1024x1024, 4 steps, seed 184, the second image of each:

| Diffusion model | Sampling | Image | Pool free after |
|---|---|---|---|
| Q8_0 GGUF (the catalog's) | 16.8 s | 21.9 s | 4.37 GiB |
| BFL FP8 | 31.6 s | 36.7 s | 4.02 GiB |

The two pictures were the same apple on the same table. sd.cpp turns each FP8 layer into BF16 as it runs.

**What the Models tab said.** With header-only copies of Comfy-Org's Krea 2 Turbo NVFP4 and unsloth's FLUX.3
Klein FP8 (torchao) put on the console: Krea 2 and FLUX.3 Klein as the family, "Part of a model", and
"Cannot run: ComfyUI NVFP4" and "Cannot run: torchao FP8" with Use off. The INT8 presets showed "Cannot run:
ComfyUI INT8" on their own rows, and the FP8 preset "FP8 (scaled)" with its note. The library's other 36
entries had no format and no new mark. `POST presets` with `{"name", "text"}` wrote the test presets. Every
test file, preset and image was deleted afterwards.

## FLUX.3 Klein at 1024x1024 after other models, and Civitai's HTTP 429 (2026-11-22)

PS5SD 1.8.4. In one start of the title: FLUX.2 Klein 9B loaded, FLUX.2 Klein 4B Q4_0 at 1024x1024 three
times, then FLUX.3 Klein Q4_K at 1024x1024 twice, then a switch to Q6_K and 1024x1024 twice, 4 steps each:

| Model | After | Image | Pool free after loading | Pool free after the image |
|---|---|---|---|---|
| FLUX.3 Klein Q4_K | Klein 4B at 1024 | 31.9 s, 28.0 s | 8.60 GiB, the largest part 8.60 | 4.76 GiB, the largest part 4.76 |
| FLUX.3 Klein Q6_K | Q4_K at 1024 | 36.6 s, 31.9 s | 8.60 GiB, the largest part 8.60 | 3.67 GiB, the largest part 3.67 |

Q6_K at 1024x1024 after Q4_K failed in 0.7 (above, "FLUX.3 Image Klein Q6_K does not fit"). It runs since
buffers can be made of several blocks. `mem_fit.cpp` has 1024x1024 as safe for FLUX.3 Klein now (896x896
before), so the hint under Generate no longer warns at the family's default size after a switch.

**Civitai's HTTP 429.** On the same day, after about 20 LoRAs from Civitai, a 1.56 GB LoRA got HTTP 429 (Too
Many Requests) from 855 MB on, on all 16 connections. The downloader waited 1 to 16 s between tries and failed
after about a minute. The next Civitai download got 429 at its first request. Retry resumes from the `.part`
file.

With 1.8.5, Retry on both, about 20 minutes later: the 1.56 GB LoRA went on from 855 MB and finished. The
580 MB one got 429 at 142 MB. Civitai's Retry-After was 300 s or more, so all 16 connections paused 300 s,
twice, and the row said "Civitai limits downloads for now (HTTP 429); trying again in N s". Then it finished
on its own: 611 s for the file. One piece's write through ftpsrv failed after the pause (the idle connection
was closed) and went through on the second try.

## Krea 2 with a LoRA of 1.56 GB (2026-11-22)

PS5SD 1.8.5, Krea 2 Turbo Q4_K_M (7.22 GB) with Qwen3-VL 4B Q4_K_M and the Wan 2.1 VAE (the preset of
`docs/MODELS.md`), 1024x1024, 8 steps, from the web UI. Read from `app.log` afterwards; not run again.

| Request | What happened | Pool free after |
|---|---|---|
| right after a start, no LoRA | 145.1 s | 4.20 GiB in 14 parts, the largest 1.00 GiB |
| the next one, with Famegrid-Spice-Preview-V2 (1.56 GB) | PS5SD ended in the first step | |

- The model is quantized, so sd.cpp keeps a LoRA next to the weights for the run ("apply lora at runtime")
  instead of merging it into them.
- The second request loaded the LoRA (0.33 s) and the text encoder again (two buffers of about 1 GiB, each of
  2 blocks), and ended after "step 0/8" of the sampling. No exception and no assertion was logged: the title
  ended at once, with nothing the server could catch.
- The weights (6.72 GiB) and the LoRA (1.45 GiB) left 3.26 GiB of the 11.44 GiB pool for the run. Without the
  LoRA, 4.72 GiB were left, and the run went through.

Since `patches/sdcpp/0090`, PS5SD does not start a run whose LoRAs stay next to the weights and leave less
than 4 GiB of the pool, about the middle of the two (`lora_refusal` in `ps5/app/mem_fit.cpp`). The weights
are the diffusion model's file (scaled for a checkpoint loaded with `--type`), the LoRAs their files. The job
fails with the code `out_of_memory` and says which LoRA size fits; the hint under Generate says it before the
run. With Krea 2 Q4_K_M, LoRAs of up to 0.7 GB fit together; FLUX.2 Klein 9B Q4_0 (5.62 GB) leaves room for
2.3 GB. Krea 2 with 0.70 GB of LoRAs ran on 2026-11-28 (below), and failed right after a start on 2026-11-30
("Krea 2 with two LoRAs right after a start"). Where between 3.26 and 4.72 GiB the limit
lies is not measured.

## The LoRA check and model info (2026-11-28)

PS5SD 1.8.6 with Krea 2 Turbo Q4_K_M (the preset of `docs/MODELS.md`). The first three requests came right
after a start, the fourth after the lookups below, a switch to an SDXL checkpoint and back. Jobs from the API
with `"temporary": true`, seed 1, looked at every 2 s, so the times are rounded up to 2 s:

| Request | LoRAs | What happened | Pool free after |
|---|---|---|---|
| 512x512, 4 steps | Famegrid-Spice-Preview-V2 (1.56 GB) | `failed` with `out_of_memory` at the first look (2 s); the title went on | 10.77 GiB in 2 parts, the largest 10.76 GiB |
| 512x512, 4 steps | none | 24 s | 3.73 GiB in 7 parts, the largest 1.44 GiB |
| 512x512, 4 steps | phone_photography_2025_krea2 (229 MB) | 20 s | 4.46 GiB in 9 parts, the largest 1.44 GiB |
| 1024x1024, 8 steps | krea2-bloomgirls-realism (469 MB) and phone_photography_2025_krea2 (229 MB) | 166 s | 3.73 GiB in 23 parts, the largest 1.55 GiB |

- The refused job's message: "its weights (7.2 GB) and the LoRAs (1.6 GB) stay in memory during the run and
  leave 3.5 GB of the console's 12.3 GB. A run needs about 4.3 GB, so PS5SD does not start it. With this model,
  LoRAs of up to 0.7 GB together fit." `POST /ps5sd/v1/app/fit` said the same (`too_big`) before, and `fits`
  for the other three.
- 0.70 GB of LoRAs is just under the limit, at the preset's size, and the run went through. sd.cpp applied the
  two in 0.65 s.

After a new start, the other ways the check counts the weights:

| Model | LoRAs | `POST app/fit` at 1024x1024 | Run |
|---|---|---|---|
| raehoshiIllustXL 1.1, an SDXL checkpoint loaded with `--type q8_0` | pokemon-cynthia (228 MB) | `fits` | 512x512, 4 steps: 10 s |
| the same | three SDXL LoRAs, 0.85 GB | `fits` | |
| FLUX.2 Klein 9B Q4_0 | its preset's two (83 MB and 169 MB) | `fits` | 1024x1024, 4 steps: 86 s; pool free after 3.13 GiB in 18 parts, the largest 0.92 GiB |
| the same | head_swap (663 MB) and klein_snofs (1.09 GB) | `fits` | |
| the same | those two and party_time (643 MB), 2.4 GB | `too_big` | |

The last one said "leave 4.3 GB ... A run needs about 4.3 GB": 4.26 GB were left and 4 GiB is 4.29 GB. Since
then, sizes that round to the same tenth show two decimals ("leave 4.26 GB ... about 4.30 GB").

**Model info.** On the same start:

- Look up online on Z-Image Turbo Q4_K (`diffusion_models/z_image_turbo-Q4_K.gguf`, a catalog file): 0.5 s.
  Hugging Face `leejet/Z-Image-Turbo-GGUF`, with the model card as the description.
- On `raehoshiIllustXL_v110.safetensors` (6.94 GB, an SDXL checkpoint, not from the catalog and with no
  link noted): 102 s, nearly all of it for the SHA-256 (about 68 MB/s). Civitai knew it (Raehoshi
  illust XL v11.0): base model, description and 6 pictures, each with its settings. Picture 1 (level 2, PG-13 on
  Civitai) became the preview: the lookup takes the first picture of level 2 or lower.
- In the web UI (headless Chrome against the console), with Krea 2 loaded: Info on the checkpoint, a picture,
  Use its settings. The model switched to the checkpoint, and then the prompt, the negative prompt,
  1024x1536, 30 steps, CFG 5, `euler_a` (Civitai's "Euler a" with "Automatic"), CLIP skip 2 and the seed
  were in the form.

## Models on extended storage (2026-11-29)

Release 1.8.6, FW 13.00. The console has an M.2 SSD as extended storage. It is mounted at `/mnt/ext1`, and
`/mnt/original_m2` shows the same files. `/mnt/ext0` and the empty `/mnt/usbN` are mount points without a
drive: ftpsrv's `AVBL` gives 1.7 MB for them, the room of `/mnt` itself. `AVBL /mnt/ext1` gave 567.8 GB,
`/data` 20.3 GB. The models took 134.9 GB of it, the LoRAs 17.7 GB.

**Reading.** `PS5SD_READTEST` (one thread, 8 MiB `pread()`s, parts not read since the console started):

| File | Part | Into | MB/s |
|---|---|---|---|
| `/data/PS5SD/models/ilustmix_v111.safetensors` | 500 MB at 0 | the heap | 1694 |
| `/mnt/ext1/GTAVIPS5.pkg` (a 212 GB file of the user's) | 500 MB at 100 GB | the heap | 1627 |
| the same | 1000 MB at 150 GB | the Vulkan buffer | 1802 |
| `/data/PS5SD/models/illustriousXL_v01.safetensors` | 1000 MB at 2 GB | the Vulkan buffer | 1883 |

- The title reads the M.2 as fast as `/data`.
- A preset that names `/mnt/ext1/PS5SD/models/sd_turbo-q8_0.gguf` (2.02 GB, put there over FTP from the PC
  at 114 MB/s) loaded its tensors in 1.13 s (the read 0.88 s), and a 512x512 image in 1 step took 2.0 s.

**Writing.** `PS5SD_DL_WRITETEST`, 6000 MB to `/mnt/ext1/PS5SD`:

| Writer | MB/s | Done |
|---|---|---|
| The title's own 8 MiB `write()`s | 600 for 1.5 GB, then 26, then 9 to 12, then 1.5 to 2.9 | 2408 MB in 121.6 s, stopped at the limit |
| ftpsrv, one 8 MiB `STOR` after the other | 218 to 320 from start to end | 6000 MB in 19.5 s (307 MB/s) |

- The title's writes slow down after about 1.5 GB on the M.2 as they do on `/data`. ftpsrv writes there at
  about 300 MB/s, nearly four times its rate to `/data` (78 to 89 MB/s, above). A move of the models writes
  through ftpsrv.

### Moving the models to the M.2

A local build of 1.9.0 (the move), on the same day, with Krea 2 Turbo loaded. `POST /ps5sd/v1/app/storage/move`:

| Run | Files | Copied | Time | Rate |
|---|---|---|---|---|
| ext1 to the console: SD-Turbo (2.02 GB) and a test LoRA | 3 | 2.03 GB | 24 s | 84 MB/s |
| The console to ext1, cancelled after 75 s | 5 of 216 | 22.7 GB | 76 s | about 300 MB/s |
| The console to ext1 again: the 5 skipped | 216 | 132.7 GB | 627 s | 212 MB/s on average |

- The models and LoRAs of the test console: 216 files, 152.7 GB, of them 134.9 GB models. Together the two
  runs took about 12 minutes.
- The rate was about 300 MB/s for the first 30 GB of the second run and its last 45 GB, and 150 to 170 MB/s
  in between (from `wan2.1_t2v_1.3B_fp16.safetensors` to `Qwen3.5-9B-Q4_K_M.gguf`). The cause is not known:
  the M.2's own write cache, or files on `/data` that read slower.
- After the cancel, `storage.txt` still said `console`, Krea 2 loaded from `/data` again, `/data` held the
  same 216 files, and ext1 held the 5 finished copies and no `.part`. The SHA-256 of Krea 2 (7.2 GB) was the
  same on both.
- After the move, every file was on ext1 with its size, nothing was left under `/data/PS5SD/models` and
  `loras`, and `AVBL /data` went from 20.3 GB to 203.7 GB. Deleting the 216 old files took 8 s.
- Krea 2 loaded from ext1, and a 512x512 image with a LoRA from ext1 (229 MB) took 24 s. A download (10 MB,
  with its info file), an upload, a note in a model's info and a delete through the API all went to ext1.
  After a restart the title came up on ext1 with Krea 2.
- A start with `storage.txt` naming `ext0`, where no drive is: the library listed no files, a download and a
  switch were refused (409), and nothing was made under `/mnt/ext0`. A move to the console then copied
  nothing and switched back.
- A close of the title while the move copied (the console to ext1, 3 test files): the move was cancelled
  after 10 s, the second file's `.part` was removed, and `storage.txt` stayed as it was.
- The 1.9.0 release build (eboot.bin `05c5b1fe`), the same day, with test files only: a move started from
  the web UI (Settings, Storage) took 4.31 GB from the console to ext1 in 15 s, and the model loaded again.
  A move was refused (409) while an image job, a download, a switch, an upload of 4 GiB and the lookup of that
  file ran. After an upload that the client cut off at 200 MB, no part of it was left, and a move started. During
  a move, a switch, a download, an upload, a LoRA delete and a note in a model's info were refused (409).
- Not tested: a USB drive as the target. The only one plugged in holds other files.

## Anima (2026-11-29)

A local build with the Anima change, before the version was set (eboot.bin `148e4fb1`), the models on the M.2 (`/mnt/ext1`). Anima in Q8_0
(vanes430's Turbo v1.1, E-stick's Aesthetic v1.1, Abiray's Base v1.0, 2.24 GB each) with mradermacher's
Qwen3 0.6B Base Q8_0 (0.64 GB) and circlestone-labs' Qwen-Image VAE (0.25 GB), decoded in 512 px tiles. The
catalog's entries downloaded 3.13 GB in 65 s, then 2.24 GB in 45 s each.

| Run | Steps, CFG | Time | A step | Pool free after it |
|---|---|---|---|---|
| Turbo, 1024x1024, first after the switch | 10, 1 | 38 s | 2.54 s | 7.35 of 11.44 GiB |
| Turbo, 1024x1024, warm | 10, 1 | 36 s | 2.54 s | 7.35 GiB |
| Turbo, 1536x1536 | 10, 1 | 104 s | 7.65 s | 6.80 GiB |
| Turbo, 832x1216 | 10, 1 | 34 s | 2.72 s | 6.80 GiB |
| Aesthetic, 1024x1024 | 30, 4.5 | 166 s, then 162 s | 5.1 s | 6.36 GiB |
| Base, 1024x1024, euler | 30, 4.5 | 166 s | 5.1 s | 6.36 GiB |
| Base, 1024x1024, er_sde | 30, 4.5 | 162 s | 5.1 s | 6.36 GiB |
| Base with a Turbo LoRA (149 MB), 1024x1024 | 10, 1 | 40 s | 2.90 s | 6.36 GiB |
| Aesthetic with `--cache-mode spectrum`, 1024x1024 | 30, 4.5 | 84 s | 16 of 30 skipped | 6.36 GiB |
| Aesthetic, 1536x1536, right after a Krea 2 image and the switch (the 1.10.0 build) | 8, 4.5 | 152 s | 15.3 s | 6.45 GiB |

- A switch to Anima answered in 2 s; the weights load with the first image (the text encoder in 0.7 s, the
  model in 1.6 s). The VAE decodes 1024x1024 in 9 s and 1536x1536 in 25 s.
- The CPU heap peaked at 1.04 GiB, with the LoRA.
- The LoRA (Civitai's "Anima Turbo LoRA", PEFT names) was told as `Anima`, and all of its 1016 tensors were
  applied at runtime. Before 1.10.0 an Anima model or LoRA was told as `Wan`.
- With Spectrum the picture kept its layout but was softer and had less contrast, so the catalog's presets
  run without it.
- A build of 1.10.0 before the Civitai fix (eboot.bin `84529280`), the same day: the catalog showed the three
  entries as installed, `POST /ps5sd/v1/app/fit` answered `fits` for 1536x1536 and `tight` for 2048x2048, and
  Turbo drew 1024x1024 in 38 s right after the switch. With Anima loaded the Create tab offered Image and
  Edit, no video, and its tag said Anima.
- The 1.10.0 release build (eboot.bin `ae3519b8`): after a reload on the Civitai tab with Anima Aesthetic
  loaded, the search ran with base model "Anima" and listed Anima LoRAs (before the fix it listed the LoRAs of
  every base model under the name "Anima"). An image at 1024x1024 in 10 steps took 38 s.

## Text from the text encoder, and Enhance (2026-11-30)

A local build of 1.10.0 with `patches/sdcpp/0092` and `0093` (eboot.bin `7485f864`), the models on the M.2.
`POST /sdcpp/v1/txt_gen` lets the text encoder of the loaded model write. There is no KV cache: the whole chat
is computed again for each token, at one input length for the job (the messages plus `max_tokens`, rounded up
to 64 tokens).

**Speed by input length.** Krea 2 Turbo's Qwen3-VL 4B Q4_K_M:

| Input length | The messages | Written | Time | Tokens a second |
|---|---|---|---|---|
| 192 | 113 tokens | 30 (`max_tokens`) | 10.3 s | 2.9 |
| 256 | 113 | 83 | 25.0 s | 3.3 |
| 320 | 113 | 89 | 32.9 s | 2.7 |
| 576 | 146 | 80 | 47.7 s | 1.7 |
| 1088 | 949 | 59 | 62.9 s | 0.9 |
| 2048 | 1759 | 54 | 109.4 s | 0.5 |

The time includes loading the encoder's weights, 1.6 to 1.8 s at the start of each text job. Enhance asks for
at most 140 tokens, so a prompt of a few words stays at 256 and a longer one runs at 320.

**Each model**, with Enhance's instruction as released, four to six prompts each ("a cat on a roof", a street
market with a sign, a portrait, a German sentence), and images between the text jobs:

| Model | Text encoder | A prompt | An image between, 1024x1024 | Largest free part after the image |
|---|---|---|---|---|
| Krea 2 Turbo Q4_K_M | Qwen3-VL 4B Q4_K_M | 73 to 108 tokens in 24 to 38 s | 138 to 144 s (8 steps) | 1.61 GiB after each of 3 |
| Z-Image Turbo Q4_K | Qwen3 4B 2507 Q4_K_M | 87 to 104 tokens in 26 to 38 s | 50 to 52 s (8 steps) | 3.56 GiB after each of 2 |
| FLUX.2 Klein 4B (the catalog's preset) | Qwen3 4B 2507 Q4_K_M | 83 to 105 tokens in 25 to 39 s | 24 to 26 s (4 steps) | 3.28 GiB after each of 2 |
| FLUX.3 Klein Q4_K | Qwen3-VL 4B Q4_K_M | 88 to 105 tokens in 26 to 36 s | 60 s (16 steps) | 4.32 GiB |
| Z-Image Turbo with Comfy-Org's `qwen_3_4b.safetensors` (8.04 GB, not quantized) | "Qwen3 4B", named from its tensors | 121 tokens in 60 s | not run | |

- Memory: the pool looked the same after every image, with text jobs between them (Krea 2: 1.61 of 11.44 GiB
  free in the largest part three times, the CPU heap 0.44 GiB with a peak of 0.70). A text job at the largest
  input, 2048 tokens, ran with Krea 2's weights loaded.
- The images after text jobs were as before.
- A cancel stopped the job 2 s later, before the next token. A model switch asked for during a text job waited
  until it had ended. Messages of 1759 tokens with `max_tokens` 512 failed at once with `invalid_request`.
- SDXL, FLUX.2 Klein 9B (Qwen3 8B) and MOSS-Image (Qwen3.5 9B): `text_generation.available` is false with the
  reason, and the route answers `422` `llm_unavailable`.
- Anima's Qwen3 0.6B Base: this build let it write, and it wrote 20 tokens of one repeated symbol. A Base
  model answers no chat, so since the release build it counts as not available, like the three above.
- Comfy-Org's `qwen_3_4b_fp8_mixed.safetensors` (5.63 GB) is told as ComfyUI NVFP4, and a switch to a preset
  with it is refused, as for every NVFP4 file.
- The web UI (headless Chrome, the page from the source against the console, Z-Image loaded): Enhance showed
  "30 of up to 140 tokens" after 9 s and put the answer into the box, with `__lora__` still in front; Undo
  gave the prompt back. Behind a running image it said "Enhance waits for the job that runs…" and wrote when
  the image was done. Stop ended a run and left the prompt as it was.
- The TV says "Ready for prompts" while a text job runs, since the app's hooks do not see it. A text job
  wrote nothing to the gallery or to `prompts.json`.

**The instruction.** Three wordings were tried, with the same prompts:

| The instruction says | What the models wrote |
|---|---|
| "keep text in quotation marks exactly as it is" | 3 of 11 answers ended with the user's own prompt in quotation marks, and some had labels ("Style:", "Composition:") |
| in every request, that words in quotation marks are writing in the picture | Qwen3 4B invented a sign or a note with writing in all 4 answers to prompts that name none |
| that sentence only when the prompt has quotation marks, and "add no writing or signs that it does not name" (released) | 21 answers from the four models: none repeated the prompt and none invented writing; "OBST 2 EURO" was there letter for letter in all 4 answers to the prompt that names it |

A German prompt came back in English. Not tested: a Qwen3-VL text encoder that is not a GGUF.

**The release build** (1.11.0, eboot `73679751`), Krea 2 Turbo Q4_K_M, after a fresh start: Enhance's
instruction with "a cat on a roof" gave 98 tokens in 31.3 s, an image at 1024x1024 in 8 steps took 144 s, and a
prompt with a sign that says "BROT" came back with the word in it, 87 tokens in 34.0 s.
`text_generation.llm.name` is "Qwen3Vl 4b Instruct". The other models were measured with the test build
above; the release build differs from it in Enhance's instruction and in the Base model's answer.

**The pool after an image depends on what ran before.** Krea 2, 1024x1024, 8 steps, no LoRA:

| What ran before the image | Pool free after it | The largest free part |
|---|---|---|
| several text jobs (the test build) | not noted | 1.61 GiB, three times |
| one text job, right after a start | 3.71 GiB, twice | 1.00 GiB |
| nothing, right after a start | 3.71 GiB | 1.47 GiB |
| that image, a text job and a second image | 4.64 GiB | not noted |

### Krea 2 with two LoRAs right after a start

Krea 2 Turbo Q4_K_M at 1024x1024 in 8 steps with krea2-bloomgirls-realism (469 MB) and
phone_photography_2025_krea2 (229 MB), 0.70 GB together, the run of 2026-11-28 that took 166 s there as the
fourth request of a session:

| Build | What ran before | The run |
|---|---|---|
| 1.11.0 | nothing, right after a start | `out_of_memory`, 3 of 3 |
| 1.11.0 | one text job | 158 s, then `out_of_memory` for the same request again |
| 1.10.0 (the release) | nothing, right after a start | `out_of_memory`, 2 of 2 |
| 1.10.0 | | one LoRA (229 MB): 144 s, twice. No LoRA: 140 s. Both LoRAs at 512x512 in 4 steps: 22 s |

- The log: "ggml_aligned_malloc: insufficient memory (attempted to allocate 139.30 MB)" and "krea2 graph
  allocation failed". The job fails with `out_of_memory`, and the title goes on.
- 1.10.0 fails the same way, so the text engine of 1.11.0 is not the cause.
- The LoRA check lets this run through ("LoRAs of up to 0.7 GB together fit"), and it then fails after the
  model has loaded. Whether it runs depends on how the pool is cut up, so the limit of 0.7 GB is too high for a
  fresh start at 1024x1024. Not fixed in 1.11.0.

## A backup on a USB drive (2026-12-05)

A local build of the change before the version was set (eboot.bin `b1510141`), started over 1.11.0 and its
state: the models and LoRAs on the M.2 (`ext1`), Krea 2 Turbo loaded. The USB drive was formatted by the PS5
as extended storage that day. It came up at `/mnt/ext0` with 459.2 GB free, and `/mnt/usb0` to `usb7` stayed
empty mount points. The app listed it as `ext0`, kind `extended`. A test LoRA of 20 MiB and two test presets
were added for the runs and removed afterwards.

| Run | Files | Copied | Skipped | Time | Rate |
|---|---|---|---|---|---|
| Copy: LoRAs and presets, ext1 to ext0 | 208 | 17.76 GB | 0 | 245.6 s | 72 MB/s |
| The same copy again, with one new preset | 209 | 9.4 MB | 61 | 0.4 s | |
| Load back, after deleting the test LoRA and a test preset | 209 | 21.0 MB | 207 | 0.1 s | |
| Copy of the models, cancelled after 26 s | 0 of 45 | 1.69 GB | 0 | 26 s | 65 MB/s |
| Move: LoRAs, ext1 to ext0, onto that copy | 177 | 9.4 MB | 61 | 5.5 s | |
| Move: LoRAs, ext0 back to ext1 | 177 | 17.76 GB | 0 | 240.4 s | 74 MB/s |
| Move: LoRAs, ext1 to ext0 (no copy there), from the web UI | 177 | 17.76 GB | 0 | 248.3 s | 72 MB/s |
| Move: LoRAs, ext0 back to ext1, from the web UI | 177 | 17.76 GB | 0 | 240.2 s | 74 MB/s |

- After the first copy both drives held the same number of files with the same total size, and no `.part`.
  The test LoRA, a preset and an info file were the same byte for byte.
- During the first copy, a 512x512 image of Krea 2 in 8 steps took 36.6 s. An upload to `loras`, a download
  and a LoRA delete were refused (409): "the LoRAs and presets are being copied to ext0; try again when the
  copy is done".
- The load back brought the test LoRA (the same byte for byte) and the deleted test preset back. A test
  preset that was changed on the console after the copy kept its change.
- The cancel: `state` `cancelled`, and the `.part` of the first file (2.5 GB) was removed. Its empty folder
  stayed.
- During a copy, a move, a second copy and a load were refused (409): "the models are being copied; try again
  when that is done". A switch to SDXS-512 went through in 2.5 s.
- Refused with 400: a copy to `usb0` and a load from `usb3` (nothing is mounted there), the LoRAs to `ext1`
  where they are, `what` with `gallery` or empty, a load from `ext1` and from the console (no copy there),
  the drive `nas`, and a body without `to`.
- After the move to ext0, `storage.txt` held `ext1` and `ext0`, the library listed 62 LoRAs from ext0, and
  sd-server started with `--lora-model-dir /mnt/ext0/PS5SD/loras`. A 512x512 image with Famegrid Spice
  (Krea 2, 1.56 GB) at 0.8 took 36.5 s, and it differed from the same seed without the LoRA. After the move
  back, `storage.txt` held `ext1` again, and Krea 2 loaded.
- ext0 took and gave about 72 MB/s, a third of the M.2's rate. The web UI's estimate used 210 MB/s for any
  extended storage and said 85 s for 17.8 GB. It now uses 72 MB/s for ext0, also when the files come from it.
- The web UI during a move, since 1.9.0: the move unloads the model through a switch, and the page took that
  for a failed switch. It said "Could not load Krea 2 Turbo (Q4_K_M). No model is loaded now;
  /data/PS5SD/app.log says why.", went to Models, and the Create tab said "Download a model or pick one under
  Models". Fixed: the page asks whether a move runs, says that the model loads again when it is done, and
  stays where it is. Checked with the fixed page on the last two moves: no such message, no jump, also after
  a reload during the move, and Generate says that no images can be made during the move.
- Not tested: an exFAT stick (`usb0` to `usb7`), FAT32, and a drive unplugged while it copies.

## A move onto a copy compares the files (2026-12-06)

A local build of the fix before the version was set (eboot.bin `b4dc1a0f`, commit `7cf13ff`), started over
1.12.0 and its state: the models and LoRAs on the M.2 (`ext1`), Krea 2 Turbo loaded, a copy of the presets on
the USB drive the PS5 formatted as extended storage (`ext0`). A synthetic test LoRA of 24 MiB was added to
the LoRAs in two versions, A and B, with the same size and other bytes. It was removed afterwards.

| Run | Files | Compared, same | Copied | Time | Rate |
|---|---|---|---|---|---|
| Copy: LoRAs, ext1 to ext0, with test LoRA A | 177 | 0 | 17.77 GB | 251.0 s | 71 MB/s |
| Then test LoRA B over A on ext1. Move: LoRAs, ext1 to ext0, onto that copy | 177 | 60 | the test LoRA and 116 small files | 244.5 s | 73 MB/s (read) |
| Move: LoRAs, ext0 back to ext1 | 177 | 0 | 17.77 GB | 238.7 s | 74 MB/s |

- This is the case 1.12.0 lost a file in: a large file on the drive with the same name and size as the one
  that moves, and other bytes. 1.12.0 skipped it by its size and deleted the source, so ext0 would have kept
  A and B would have been gone.
- With the fix, the move read both. The 60 large LoRAs that were the same were skipped (`skipped` 60). The
  test LoRA differed in its first 8 MiB block; the log said "loras/zz-ps5sd-movetest.safetensors on the
  drive has other bytes; copied over it", and `bytes_total` grew by those 8 MiB. Afterwards ext0 held B
  (the same SHA-256), and the LoRAs on ext1 were deleted.
- The cost: 1.12.0 moved onto the same copy in 5.5 s. Reading the copy on ext0 runs at its rate, about
  72 MB/s, so the move now takes about as long as a copy of the files would.
- After the move back, ext1 held the same 176 LoRAs with the same total size as before the run, and Krea 2
  was loaded again after each move.

## MOSS-Image Enhance (2026-12-24)

A 1.12.1 build with both Enhance patches (the own output head and Qwen3.5's tokenizer.json) on FW 13.60, the **MOSS-Image 4-step (Q4_0)** preset with Qwen3.5 9B Q4_K_M
and its `qwen3.5-tokenizer.json`. The text encoder's own output head (`output.weight`, 4096 × 248320,
Q6_K) is loaded with the rest of the text model, and its external tokenizer is read through `HFTokenizer`.

| Run | Prompt tokens | New tokens | Time | Text |
|---|---|---|---|---|
| POST `/sdcpp/v1/txt_gen` "Say hi." | 15 | 2 | 4.37 s | "Hi there" |
| POST `/sdcpp/v1/txt_gen` short image prompt | 39 | 32 | 11.29 s | a 32-token description of a cat on a rooftop at sunset |

Writing ran at about 3 tokens a second (32 tokens in 10.86 s after the prompt). The whole sequence is
computed again for each token, as for Qwen3 and Qwen3-VL. `GET /sdcpp/v1/capabilities` reported
`text_generation.available = true` with `{"arch": "qwen3.5", "name": "Qwen3.5-9B", "size": "9B",
"instruct": true}`. An image still ran with the head loaded: MOSS-Image 4-step at 1024×1024, 4 steps,
CFG 1, took 33.9 s and completed. The loaded params were 8745.31 MB in all (text encoders 5406.91 MB,
diffusion model 3173.97 MB, VAE 164.43 MB), so the extra output head fits with the image run.

## Qwen3-8B Enhance (2026-12-24)

FLUX.2 Klein 9B (Q4_0, 5.6 GB) with Qwen3-8B Q4_K_M (5.0 GB) on FW 13.60, the same patches. The Qwen3 8B
text encoder has an output head of its own (`output.weight`), which the loader now loads (`0094`).

| Run | Prompt tokens | New tokens | Time | Text |
|---|---|---|---|---|
| POST `/sdcpp/v1/txt_gen` "Say hi." | 15 | 2 | 3.84 s | "Hello!" |
| POST `/sdcpp/v1/txt_gen` short image prompt | 38 | 25 | 7.65 s | A cat perches on the edge of a roof as the sun dips below the horizon, casting golden light across the sky. |

`GET /sdcpp/v1/capabilities` reported `text_generation.available = true` with `{"arch": "qwen3", "name":
"Qwen3-8B", "size": "8B", "instruct": true}`. Writing ran at about 3.3 tokens a second.
