# PS5SD HTTP API

PS5SD runs stable-diffusion.cpp's `sd-server` inside the title. One server on port 7860 (or the port that
`server-args.txt` names) serves the web UI and four APIs:

| Base | What it is |
|---|---|
| `/` | the web UI |
| `/sdapi/v1/` | the AUTOMATIC1111 (A1111) API, for clients made for it |
| `/v1/` | the OpenAI images API |
| `/sdcpp/v1/` | sd-server's own API, with async jobs |
| `/ps5sd/v1/` | PS5SD's routes: the gallery, the job queue, the model library and the downloader |

Every route allows any origin (CORS, without credentials), so a page on a PC can call the console
directly. Until you turn on the [API key](#the-api-key), there is no authentication: anyone who reaches
port 7860 can use the console, so keep it on your own network.

A request body is at most 64 MB (`413` above that); uploads (`PUT .../uploads/...`) have no limit.

Send a JSON body with `Content-Type: application/json`. curl's `-d` otherwise sends form data, which the
server reads only up to 8 KB, so a larger body (a base64 image, say) needs the header.

The examples use `<console>` for the PS5's address.

## OpenAPI

`GET /ps5sd/v1/app/openapi.json` describes every route of this page as [OpenAPI](https://spec.openapis.org/oas/v3.1.0)
3.1, since 0.9.17: its parameters, bodies, answers and errors. Tools such as Swagger UI, Postman or a client
generator read it. It answers without the API key.

```sh
curl http://<console>:7860/ps5sd/v1/app/openapi.json
```

The file is `ps5/app/openapi.json` in the source. CI checks that it lists every route the server and the
app register, and no other (`scripts/check-openapi.py`).

## Errors

Since 0.9.15, every answer of 400 and more has one shape, on every route (A1111, OpenAI, sd-server's own and
PS5SD's):

```json
{"error": {"code": "out_of_memory", "message": "Not enough memory on the console for this run. ..."}}
```

- `message` is for people: what happened and what to do.
- `code` is for programs: test it, not the message. A failed job has the same `error` (see
  [sd-server's own API](#sd-servers-own-api)).
- An answer may have more fields next to `error`.

| Code | Status | Meaning |
|---|---|---|
| `invalid_request` | 400 | the body is not JSON, a field is missing or of the wrong type, a value is not allowed |
| `too_many` | 400 | a write would pass a limit of the prompt collections (200 collections, 2000 entries in one; see [Prompt collections](#prompt-collections)) |
| `unauthorized` | 401 | the API key is needed, or it is wrong |
| `forbidden` | 403 | a request with the login cookie lacks the header `X-PS5SD-Request` |
| `not_found` | 404 | no such route, file, job, download or preset (`loras/lookup`, `models/lookup`: Civitai does not know the file) |
| `model_not_found` | 404 | no such model (`models/active`, `sd_model_checkpoint`) |
| `no_lora` | 404 | no such LoRA file (`loras/lookup/<path>`) |
| `no_model` | 404 | no such model file (`models/lookup/<path>`) |
| `method_not_allowed` | 405 | the route exists, but not for this method |
| `conflict` | 409 | the thing is there already, or is busy (a download, an upload, a file name) |
| `switching` | 409 | a model switch is running |
| `stopping` | 409, 503 | the title is closing |
| `in_use` | 409 | the model or preset is loaded; switch to another one first |
| `expired` | 410 | the job ended so long ago that its result is gone |
| `payload_too_large` | 413 | the body is over 64 MB |
| `model_part` | 422 | the file is only a part of a model (see `part` below) |
| `model_format` | 422 | a file of the model is in a weight format this build cannot run (see `format` below) |
| `unprocessable` | 422 | the request is well formed, but cannot be done (a 422 that is not `model_part` or `model_format`) |
| `rate_limited` | 429 | too many wrong API keys; `Retry-After` says how long to wait |
| `queue_full` | 429 | the job queue is full |
| `too_many_streams` | 429 | four event streams are open already (see [Events](#events-progress-without-polling)) |
| `generation_failed` | 500 | the run failed; the message has the server's last error |
| `load_failed` | 500 | the model a request waited for did not load; the message says why (the server went back to the last model that worked) |
| `out_of_memory` | 500 | the console ran out of memory for this run |
| `cancelled` | 500 | the run was stopped (a synchronous route after `POST /sdapi/v1/interrupt`) |
| `server_error` | 500 | anything else that went wrong in the server |
| `not_implemented` | 501 | the route is not supported |
| `bad_gateway` | 502 | Hugging Face or Civitai did not answer as expected |
| `standby` | 503 | no model is loaded (see [Standby](#standby-no-model)) |
| `unavailable` | 503 | the server cannot answer now (a 503 that is not `standby` or `stopping`) |
| `timeout` | 504 | the model a request waited for had not loaded after 10 minutes |
| `storage_full` | 507 | the console's storage is full |

Any other status gives `http_<status>`. Before 0.9.15 most routes answered
`{"error": "text"}`, with `"auth_required": true` or `"standby": true` next to it; those flags are now the codes
`unauthorized` and `standby`.

## The API key

With an API key, every request needs it. The key is 32 random bytes the console makes, written as 52
letters and digits (`a-z`, `2-7`). It is kept in `/data/PS5SD/api-key.txt` and shown on the TV, under the
address, in groups of four.

Turn it on in the web UI: Settings, **API key**, **Turn on**. The same place shows the key (**Show key**),
makes a new one (**New key**; the old one stops working at once), turns it off (**Turn off**) and signs the
browser out (**Sign out**). A browser signs in
with the key once; it keeps a cookie for a year. While the TV shows the key, its QR code carries it too
(`http://<console>:7860/#key=<key>`): a phone that scans it is signed in, and the page takes the key
out of its address. Lost the key and cannot see the TV? Delete
`/data/PS5SD/api-key.txt` over FTP and start the title again: the key is off.

A client sends the key in one of these:

| | For |
|---|---|
| `Authorization: Bearer <key>` | OpenAI clients: the key is their API key |
| `Authorization: Basic` with the key as the password, any user name | A1111 clients with an API login (`--api-auth`) |
| `X-API-Key: <key>` | anything else |

```sh
curl -H "Authorization: Bearer <key>" http://<console>:7860/sdapi/v1/sd-models
curl -u any:<key> http://<console>:7860/sdapi/v1/sd-models
```

- Without the key: `401` with the code `unauthorized`.
- Five wrong keys in a row from one client lock it out for 1 s, then 2, 4, ... up to 60 s: `429` with
  the code `rate_limited` and `Retry-After`. Each wrong key is in the log (`app.log` and the TV's log). Behind a proxy the client is
  the address in `CF-Connecting-IP` or `X-Forwarded-For`.
- Open without the key: `GET /` (the web UI, which then asks for the key), `GET /ps5sd/v1/health`
  (`{"status": "ok"}`, for a proxy or a monitor), `GET /ps5sd/v1/app/openapi.json` (see
  [OpenAPI](#openapi)), `GET /ps5sd/v1/app/icon.png` and `GET /ps5sd/v1/app/manifest.webmanifest` (the title's
  icon and the web app manifest, which a browser fetches without the key) and the routes below.

| Route | |
|---|---|
| `GET /ps5sd/v1/auth` | `{"required": bool, "authenticated": bool}`: whether a key is needed, and whether this request has it |
| `POST /ps5sd/v1/auth/login` | `{"key": "..."}` (spaces and dashes are left out): sets the cookie `ps5sd_key` (`HttpOnly`, `SameSite=Strict`, `Secure` behind HTTPS); `401` for a wrong key |
| `POST /ps5sd/v1/auth/logout` | deletes the cookie |
| `GET /ps5sd/v1/app/auth` | `{"enabled": bool, "key": "..."}` (needs the key, of course) |
| `POST /ps5sd/v1/app/auth/enable` | makes a new key, also when there is one: `{"enabled": true, "key": "..."}` |
| `POST /ps5sd/v1/app/auth/disable` | no key any more |

A `POST`, `PUT` or `DELETE` that carries the key only as the cookie also needs the header
`X-PS5SD-Request` (any value; the web UI sends it). A page of another site cannot add that header, so it
cannot use the cookie of a signed-in browser.

### From outside your network

Do not forward port 7860 on your router: the console speaks plain HTTP, so the key would cross the
internet readable. Put HTTPS in front of it, on another machine in your network (a PC, a Raspberry Pi, a
NAS), and turn the key on first.

The key protects port 7860 only. The console's other homebrew services (ftpsrv on 2121, elfldr on 9021,
and so on) have no password: never make them reachable from the internet. Anyone on your own network can
read the key over FTP (`/data/PS5SD/api-key.txt`), as they can every other file.

**Cloudflare Tunnel** (a domain on Cloudflare, nothing opened on the router). On the machine in your
network, with [cloudflared](https://developers.cloudflare.com/cloudflare-one/connections/connect-networks/):

```sh
cloudflared tunnel login
cloudflared tunnel create ps5sd
cloudflared tunnel route dns ps5sd sd.example.com
```

`~/.cloudflared/config.yml`:

```yaml
tunnel: ps5sd
credentials-file: /home/<you>/.cloudflared/<tunnel id>.json
ingress:
  - hostname: sd.example.com
    service: http://<console>:7860
  - service: http_status:404
```

Then `cloudflared tunnel run ps5sd` (or `cloudflared service install`), and open
`https://sd.example.com`. For a quick test without a domain, `cloudflared tunnel --url
http://<console>:7860` prints a temporary `trycloudflare.com` address.

Cloudflare's limits, on the free plan:

- A request body is at most 100 MB, so model uploads through the tunnel fail. Upload in your network, or
  let the console download the model (Models, Get more, Add by link).
- Cloudflare gives up on a response after 100 s (`524`). The web UI uses jobs (`/sdcpp/v1/img_gen`), which
  answer at once. A client of the synchronous routes (`/sdapi/v1/txt2img`, `/v1/images/generations`)
  fails on images that take longer; use `img_gen` and poll the job instead.
- Cloudflare Access can ask for a login in front of the console as well. API clients then also need an
  Access service token.

**A VPN** (Tailscale, WireGuard, your router's VPN) keeps the console off the internet altogether: the phone
or laptop joins your network and uses `http://<console>:7860` as at home. Tailscale on a machine in your
network as a subnet router (`tailscale up --advertise-routes=<your network>/24`, then approve the route
in Tailscale's admin page) reaches the console without installing anything on it.

**Your own reverse proxy**, for example [Caddy](https://caddyserver.com) with a domain pointing at your
router and port 443 forwarded to it (Caddy gets the certificate itself):

```text
sd.example.com {
    reverse_proxy <console>:7860
}
```

The web UI works at the root of a host name, not under a path (`https://example.com/sd/` does not).

## One model at a time

The server holds one model in memory. A model is a **library entry**:

- a **preset** in `/data/PS5SD/presets/<id>.txt`: the model files, the server options that suit it and
  its default settings;
- a **checkpoint**: a single `.safetensors`, `.ckpt` or `.gguf` file directly in `/data/PS5SD/models`
  (its id is the file name).

The models and the LoRAs can be on another drive (see [Moving the models and LoRAs](#moving-the-models-and-loras)).
`/data/PS5SD/models` and `/data/PS5SD/loras` in this document then mean `/mnt/<drive>/PS5SD/models` and
`/mnt/<drive>/PS5SD/loras`. A preset's relative paths are read from the models folder wherever it is.

`/data/PS5SD/model.txt` names the active entry. Switching the model writes that file and loads the new
entry into the running server. Before it loads, the server finishes the job that is running.

`/data/PS5SD/server-args.txt` holds more sd-server options, one a line (an option and its value on lines of
their own). The title reads it when it starts. With a library entry, the model options in it (`-m`,
`--diffusion-model`, `--vae`, `--llm` and the like, with their values) are left out, because the entry names
the model files. The other options are added after the entry's own, and an option that the title sets by
itself (`--listen-port`, `--output-dir`, `--backend`, ...) is not set again when the file names it. Without
`model.txt`, the file must name the model.

- A switch takes as long as loading the model: a few seconds for small models, about a minute for SDXL
  or FLUX.
- Since 0.9.16 the server stays up during a switch: the web UI, the gallery, the library, the job list and
  the [event stream](#events-progress-without-polling) keep answering, and `GET /ps5sd/v1/app/models`
  reports `"switching": true`.
- A request that needs the model (generating, upscaling, the capabilities, the LoRA and upscaler lists)
  waits until the new one has loaded, and then runs on it. A job queued meanwhile stays `queued`.
- If the new model does not load, the server goes back to the last model that worked.
- If no model has ever loaded, it goes to **standby**.

There is no separate unload. On the console, memory that the server frees does not go back to the pool
the next model is loaded from. Unloading would free nothing that a switch does not free.

### Standby: no model

When there is no model (a fresh install), or the only one does not load, the server runs without one.
In standby it serves everything that needs no model: the web UI, the gallery, `/ps5sd/v1/app/*` (the
library, the downloader and switching), the job list and the event stream.

The routes that need the model answer `503` with the code `standby`, and a queued job fails with that
code. In standby,
`GET /ps5sd/v1/app/models` reports `"standby": true`. A switch (`POST /ps5sd/v1/app/models/active`)
loads a model and ends standby.

## The console's readings

`GET /ps5sd/v1/app/console` answers with the console's temperature, power, fan and load, now and over the
last two minutes and the last hour. The web UI's header and its Settings tab show them, and so does the TV.

```json
{
  "exporter": "running",
  "now": { "soc_c": 52.1, "cpu_c": 49.0, "watts": 61.3, "fan": 0.23, "cpu_ghz": 3.5, "cpu": 0.12, "job": 0.98 },
  "sensors": { "cpu": 49.0, "soc0": 51.0, "soc1": 52.1 },
  "seconds": { "soc_c": [ ... ], "watts": [ ... ], ... },
  "seconds_interval": 1,
  "minutes": { "soc_c": [ ... ], ... },
  "minutes_interval": 30,
  "fan_control": { "mode": "cool", "manual_target": 85, "state": "running", "stock": 91, "target": 88, "wanted": 85 }
}
```

- `soc_c` is the hottest of the SoC's sensors and `cpu_c` the CPU's, in °C. `watts` is the whole SoC
  (CPU, GPU and memory). `fan` is the fan's duty from 0 to 1; its speed cannot be read. `cpu_ghz` is the
  CPU's clock.
- `cpu` is the share of all the console's CPUs that PS5SD itself uses (`getrusage`), from 0 to 1.
- `job` is the share of the last second in which an image or video job ran. The GPU has no load reading;
  while a job runs it is the GPU that works.
- `seconds` has a point a second for 120 s, `minutes` the mean of each 30 s for an hour, oldest first.
  A value that was not read is `null`.
- The temperature, the power, the fan and the clock come from
  [ps5-exporter](https://github.com/Marice/ps5-exporter) (GPL-3.0), a payload that serves them on
  `127.0.0.1:9100`: a PS5 app may not read them. PS5SD carries a copy (`payloads/ps5-exporter.elf`)
  and sends it to the ELF loader on port 9021 when nothing answers on 9100. `exporter` says how that
  went: `running`, `not running` (started, not answering yet), `not answering` (sent twice, a minute
apart, and still silent) or `no ELF loader`. Without it those
  values are `null`; `cpu` and `job` are there either way. The exporter keeps running after PS5SD closes,
  until the console restarts.
- `fan_control` is the fan mode (App settings, `fan`) and what it does. `state` is `off` (Quiet),
  `starting`, `running`, `no ELF loader` or `not answering`. `stock` is the console's own target
  temperature, `target` the one it has now and `wanted` the mode's, in °C; `null` until the payload
  answers.

## Model library and switching

| Route | |
|---|---|
| `GET /ps5sd/v1/app/info` | `{"name": "PS5SD", "version": "1.2.1", "sd_cpp": {"version", "commit"}}` |
| `GET /ps5sd/v1/app/docs/<name>` | `MODELS.md`, `API.md` or `openapi.json` as the title carries them (`text/markdown`, the last `application/json`), for the web UI's Help tab; any other name is a 404 |
| `GET /ps5sd/v1/app/models` | the library; see below |
| `GET /ps5sd/v1/app/models/files` | `{"files": [{"path", "bytes", "part", "family", "format"}]}`: every model file in `/data/PS5SD/models` and its subfolders (`path` relative to it), and the tokenizers (`.json` in `tokenizers/`, `part` `tokenizer`), by path. `part`, `family` and `format` as for a model (below). The web UI's Make a preset picks a text encoder and a VAE from these |
| `POST /ps5sd/v1/app/models/active` | `{"id": "<id>"}`: switch to that entry; the responses are below |
| `DELETE /ps5sd/v1/app/models/<id>` | delete an entry; see below |
| `POST /ps5sd/v1/app/fit` | the body of an `img_gen` or `vid_gen` request: will it fit in the GPU memory of the loaded model? The body needs `width` and `height` (`400` without them); `hires` (an object with `enabled` and `scale`), `control_image` or `"control": true` (a guide image, which has limits of its own), `video_frames` (the frame count) and `lora` (`[{"path"}]`, paths in `/data/PS5SD/loras` as `GET /ps5sd/v1/app/loras` lists them) are optional. The answer is `{"verdict", "message", "family", "width", "height", "frames"}`, with `width` and `height` of the largest pass (the hires target). `verdict` is `fits`, `tight` (larger than measured, or than every run since the model loaded: it may run out of memory, and a restart of PS5SD gives the most room) or `too_big` (measured not to fit, or LoRAs that leave too little memory); `message` says it for people. Nothing runs. Only the LoRA case refuses a run too (see "A run whose LoRAs leave too little memory" under sd-server's own API). See [CONSOLE.md](CONSOLE.md#memory-what-fits-and-why-runs-failed-2026-10-22) |
| `GET /ps5sd/v1/app/loras` | `{"loras": [{"name", "path", "bytes", "family"}]}`: the LoRA files in `/data/PS5SD/loras` and its subfolders; `family` as for a model (below). An entry also has, when they are known, `trigger`, `triggers`, `trigger_mode`, `trigger_count`, `weight`, `base`, `preview`, `preview_nsfw_level`, `info` and `lookup` (see [LoRA info](#lora-info)) |
| `DELETE /ps5sd/v1/app/loras/<path>` | delete one LoRA file with its info file and preview; the answer is the list as `GET` gives it |
| `GET /ps5sd/v1/app/loras/info/<path>` | what is known about a LoRA: see [LoRA info](#lora-info) |
| `POST /ps5sd/v1/app/loras/info/<path>` | `{"trigger": "pixel art", "triggers": [...], "trigger_mode": "all", "trigger_count": 2, "weight": 0.8, "notes": "...", "description": "..."}`: set any of these in the LoRA's info file |
| `POST /ps5sd/v1/app/loras/lookup/<path>` | look the LoRA up on Civitai or Hugging Face and fill its info file |
| `GET /ps5sd/v1/app/loras/preview/<path>` | the LoRA's preview image |
| `POST /ps5sd/v1/app/loras/preview/<path>` | `{"image": 0}`: make that example picture of the info the LoRA's preview |
| `GET`, `POST /ps5sd/v1/app/models/info/<path>` | what is known about a model file, and its notes: see [Model info](#model-info) |
| `POST /ps5sd/v1/app/models/lookup/<path>` | look the model file up on Civitai or Hugging Face |
| `GET`, `POST /ps5sd/v1/app/models/preview/<path>` | the model file's preview image; `{"image": 0}` makes an example picture the preview |

`GET /ps5sd/v1/app/models` returns:

```json
{"active": "flux3-klein-q4", "loaded": "flux3-klein-q4", "switching": false, "standby": false,
 "models": [{"id": "flux3-klein-q4", "name": "FLUX.3 Image Klein (Q4_K)", "kind": "preset",
             "bytes": 4912345678, "files": ["..."], "missing": [], "base": "", "control_net": "",
             "family": "FLUX.3 Klein", "model_file": "flux-3-klein-Q4_K.gguf", "defaults": {"steps": "16", "cfg": "1", "width": "1024", "height": "1024", "sampler": "euler"}}]}
```

- `base` is set for a saved preset (below): the id of the model it is a preset of.
- `prompt` and `negative` are the preset's prompt starters (`# prompt:`, `# negative:`), `""` for none.
  While the preset is loaded, the server puts them before the prompt and the negative prompt of every
  request, on every route (A1111, OpenAI, `img_gen`, `vid_gen`), joined with `, `. A prompt that starts with
  its starter already does not get it twice, so the prompt saved in an image can be sent again as it is.

- `active` is the entry `model.txt` names.
- `load_error` is `{"id", "message"}` when the last model asked for did not load, with the reason: what
  sd.cpp logged as an error, or what the file is (below). It is `null` otherwise, and is cleared by the
  next switch.
- `part` is set for a single file that is only a part of a model, told from its tensor names:
  `diffusion model` (a network without its text encoder, as FLUX, Z-Image and Wan come), `text encoder`
  (CLIP, T5, an LLM such as Qwen3) or `VAE`. Such a file runs only in a preset that names the other
  files ([MODELS.md](MODELS.md#presets-models-of-several-files-and-options)), and a switch to it is
  refused with `422`. `""` for a preset and for a file that runs alone.
- `format` is set when a file of the entry is in a weight format that stable-diffusion.cpp runs otherwise than
  a GGUF, or not at all: `{"file", "label", "note", "loads"}`. `label` is `ComfyUI NVFP4`, `ComfyUI INT8`,
  `ComfyUI INT4 (W4A4)`, `ComfyUI W4A8`, `ComfyUI quantized` (a `.comfy_quant` tensor that cannot be read),
  `INT8` (I8 weights without a format), `torchao FP8`, `torchao INT8`, `torchao`, `FP8 (scaled)` or `FP8`; `note` says what it means on the PS5. With `"loads": false` a switch to the entry
  is refused with `422` and the code `model_format`
  ([MODELS.md](MODELS.md#files-made-for-comfyui)). `null` for ordinary files.
- `loaded` is the entry the server has ready. It is `""` while a model loads and in standby.
- `missing` lists the entry's files that are not on the console. An entry with missing files cannot be
  loaded.
- `control_net` is the file name of the preset's `--control-net` (see [MODELS.md](MODELS.md#controlnet)), or `""`.
- `family` is the network the entry runs, read from the tensor names and shapes of its diffusion model
  (not from its name or metadata): `FLUX.1`, `FLUX.2 Klein 4B`, `FLUX.2 Klein 9B`, `FLUX.2 Dev`, `FLUX.3 Klein`,
  `SDXL`, `SD 2.1`, `SD 1.5`, `SD 3`, `Wan 1.3B`, `Wan 5B`, `Wan 14B`, `Z-Image`, `MOSS-Image`, `Krea 2`, `Anima` (since 1.10.0); `FLUX`, `FLUX.2` or `Wan` when only the
  kind can be told, `""` when nothing can (a `.ckpt`). A LoRA's `family` (`/ps5sd/v1/app/loras`) uses the same names: a
  LoRA works on a model of the same family.
- `model_file` is the file name of the entry's main model file: its diffusion model, else its checkpoint.
  A saved preset has its base's. The web UI shows the presets of one model file together.
- `model_path` is the same file's path in `/data/PS5SD/models` (`diffusion_models/flux-2-klein-4b-Q4_K_M.gguf`),
  the `<path>` of the [model info](#model-info) routes; `""` when the file is elsewhere. When the file has an
  info file or a preview, the entry also has `info`, `preview`, `preview_nsfw_level` and `lookup`, as a LoRA has
  them.
- `defaults` are the settings that suit the model. The web UI applies them when you press **Use**. With
  the entry loaded, `steps`, `cfg`, `sampler`, `scheduler`, `width` and `height` are also **the server's
  defaults**: a request that names none of them gets these values, and a request that names one overrides
  it (`steps`, `cfg_scale`, `sampler_name`, `scheduler`, `width` and `height` on the A1111 routes). So is
  `clip_skip` (1 to 12; `clip_skip` in a request overrides it); without it sd.cpp takes 2 for SDXL and SD 2
  and 1 for SD 1.5. A `clip_skip` of 1 counts only for an SD 1.x model: any other keeps its own, because
  with 1 an SDXL model makes noise. They win
  over the same options in `server-args.txt`, which stay the defaults of a model without settings. A value
  that cannot be an option (not a number, a size below 64 or above 4096, ...) is left out.

`POST /ps5sd/v1/app/models/active` answers:

| Status | Meaning |
|---|---|
| `202` | the switch has started; poll `GET models` until `loaded` is the new id |
| `200` | that entry is loaded already, or it loads with the same arguments as the loaded one (a saved preset of it): the switch is done, without a restart, and its settings become the server's defaults |
| `400` | the body is not `{"id": "..."}` |
| `404` | there is no such entry |
| `409` | a switch is already running, or the title is stopping |
| `422` | the entry is a single file that is only a part of a model (`part`); `error` says what is missing and what to do |
| `500` | `model.txt` could not be written |

`DELETE /ps5sd/v1/app/models/<id>` deletes an entry:

- **A saved preset** (it has a `base`): only its own file. A model file is never deleted with it.
- **A preset that is a model** (no `base`): its file is deleted together with the model files it names. A
  file stays when another preset or the loaded model uses it, for example a shared VAE.
- **A checkpoint:** the file is deleted. A checkpoint that a preset names cannot be deleted; delete the
  preset instead.

The saved presets of the entry (`base` is its id) are deleted with it, and so are the info file (when the
title wrote it: it has the key `ps5sd`) and the preview of each model file that is deleted. The answer is the library, plus
`"deleted"` (the deleted files) and `"kept"` (the files that stayed). `409` means the entry or a preset of
it is in use, or a switch is running; `404` that there is no such entry.

### LoRA info

A LoRA can have an info file next to it, `<name>.json` (`style/pixel-art-xl.safetensors` has
`style/pixel-art-xl.json`), and a preview image, `<name>.preview.png`, `.jpeg`, `.jpg` or `.webp`. The info file
has [AUTOMATIC1111](https://github.com/AUTOMATIC1111/stable-diffusion-webui)'s keys, so a LoRA folder copied
from A1111 brings its info along, and A1111 reads ours: `description`, `sd version`, `activation text`,
`preferred weight` (0 means none), `negative text` and `notes`. What the title found out goes under the key
`ps5sd`: `source` (the link the file was downloaded from), `sha256` (with `sha256_size` and `sha256_mtime`, so
the file is hashed again only when it changed), `civitai`, `hf`, `images`, `preview`, `preview_nsfw_level`,
`looked_up` and `lookup`. Keys the title does not know stay when it writes the file again. An A1111 preview
(`<name>.png`, `.jpg`, `.jpeg` or `.webp`) counts as a preview too. The info files and previews are not LoRAs,
models or gallery files, and they are in no list.

`<path>` is the LoRA's `path` as `GET /ps5sd/v1/app/loras` gives it, each part URL-encoded. A path with `..`, an
absolute path or a name that is not a model file is a `400` (`invalid_request`).

`GET /ps5sd/v1/app/loras/info/<path>` answers with what is known. A field that is not known is left out:

```json
{"path": "style/pixel-art-xl.safetensors", "trigger": "pixel art, pixelated",
 "triggers": [{"text": "pixel art", "on": true}, {"text": "pixelated", "on": false}],
 "trigger_mode": "all", "trigger_count": 2, "weight": 0.8, "description": "Pixel Art XL ...",
 "notes": "", "base": "SDXL 1.0", "source": "https://civitai.com/api/download/models/135931",
 "sha256": "BBF3D8DEFBFB3FB71331545225C0CF50C74A748D2525F7C19EBB8F74445DE274",
 "civitai": {"model_id": 120096, "version_id": 135931, "model": "Pixel Art XL", "version": "v1.1",
             "base_model": "SDXL 1.0", "url": "https://civitai.com/models/120096?modelVersionId=135931"},
 "images": [{"url": "https://image.civitai.com/.../width=450/1918193.jpeg", "full": "https://image.civitai.com/.../original=true/1918193.jpeg",
             "nsfw_level": 1, "width": 1024, "height": 1024,
             "meta": {"prompt": "pixel art, a castle", "negative": "blurry", "steps": 30, "cfg": 7, "sampler": "DPM++ 2M Karras",
                      "scheduler": "Karras", "seed": 42, "width": 1024, "height": 1024, "clip_skip": 2,
                      "loras": [{"name": "Pixel Art XL", "weight": 1.2}]}}],
 "preview": true, "preview_nsfw_level": 1, "looked_up": "2026-11-21T22:00:00Z", "lookup": "found"}
```

- `triggers` are the trigger words (see [Trigger words](#trigger-words)); `trigger` is the texts of all of them
  joined with `, `, which is the `activation text`. `weight` is the preferred weight, `base` the base model (`sd version`, else
  Civitai's `base_model`). A LoRA without an info file answers `{"path": ...}` (and `"preview": true` when an A1111
  preview is there). `404` (`not_found`) when the LoRA is not there.
- `hf` is `{"repo", "url"}` for a LoRA found on Hugging Face. Its `images` have no `nsfw_level`.
- An image from Civitai has `full`, the whole picture (`url` is 450 pixels wide), and `meta` when Civitai knows
  what it was made with (since 1.8.6): `prompt` (at most 6000 bytes), `negative` (at most 3000), `steps`, `cfg`,
  `sampler` and `scheduler` (the names as Civitai has them: AUTOMATIC1111's `DPM++ 2M Karras` and `Karras`, or
  ComfyUI's `normal`), `seed`, `width` and `height` (64 to 4096), `clip_skip`, and `loras` (at most 10, by the
  name Civitai gives, which may be a file name). Civitai sends A1111's keys (`Size`, `Schedule type`, `resources`)
  or ComfyUI's (`width`, `height`, `scheduler`, `additionalResources`); both are read. Only what is there and
  makes sense; a lookup from before 1.8.6 kept none.
- `lookup` is `found` or `not_found`, after a lookup.
- `POST` merges the fields of its body into the info file and creates it. `trigger`, `notes` and `description` are
  strings of at most 20000 bytes (`trigger` becomes the list, see below); `weight` is a number from -100 to 100, or `null` or `0` to clear it. The rest
  of the file stays. The answer is the same as `GET`. `400` for a body that is not an object or a value of the
  wrong type.
- `GET /ps5sd/v1/app/loras/preview/<path>` sends the image with its `Content-Type` (`image/png`, `image/jpeg` or
  `image/webp`), the `.preview.` file first. `404` when there is none, `413` for one over 16 MiB. It takes the API key
  as a cookie like the other routes, so an `<img>` works.
- `POST /ps5sd/v1/app/loras/preview/<path>` with `{"image": n}` makes picture `n` of `images` (from 0) the preview
  (since 1.8.6): the console downloads it (at most 4 MB, PNG, JPEG or WebP) as `<name>.preview.<ext>`, and an older
  `<name>.preview.*` goes. An A1111 `<name>.png` stays, but no longer counts. `preview_nsfw_level` becomes the
  picture's level. The answer is the same as `GET` info. `400` when the body is not `{"image": n}` or there is no
  picture `n`, `502` (`bad_gateway`) when the picture cannot be fetched or is not one of those formats.

`POST /ps5sd/v1/app/loras/lookup/<path>` (no body) looks the LoRA up and fills the info file. It asks, in this order,
and stops at the first that knows it:

1. Civitai's model version, when `ps5sd.civitai.version_id` is set (a download from Civitai sets it) or `source` is a
   Civitai link: `/api/v1/model-versions/<id>`.
2. Hugging Face, when `source` is a Hugging Face link: `/api/models/<owner>/<repo>`. `cardData.instance_prompt` is the
   trigger word (one item for a string, one each for a list), `cardData.base_model` the base, the widget's images the images. A repository that needs a token (`401`
   or `403`) or is gone counts as not known.
3. The file's SHA-256, looked up on Civitai: `/api/v1/model-versions/by-hash/<sha256>`. A large file takes a while to
   hash (about 100 s for 7 GB on the console); the hash is kept, and a later lookup with the same file size and time does not hash again.

From a Civitai version the title takes `trainedWords` as the trigger words (one item each; an item with commas stays one phrase), `baseModel` as the base, the
model's and the version's name, up to 6 images (`/original=true/` in a URL becomes `/width=450/`), and the model's
description (`/api/v1/models/<id>`; HTML turned into plain text, at most 2000 characters). The Civitai token
(below) goes along. A lookup fills the trigger words, `description` and `sd version` only when they are empty (a LoRA that has a list, or an `activation text`, keeps its words), and
`Unknown` counts as empty for `sd version`: what you wrote stays. `ps5sd` is always refreshed.

The preview is the first image whose `nsfw_level` is 2 or less (else the first), downloaded as `<name>.preview.<ext>`
(at most 4 MB; the extension comes from the `Content-Type`, which must be PNG, JPEG or WebP). A LoRA that has a
preview, its own or one from A1111, keeps it. `preview_nsfw_level` is the level of the image kept (Civitai's levels:
1 none, 2 soft, 4 mature, 8 X, 16 XXX).

The answer is `200` as `GET` gives it, with `"lookup": "found"`. `404` with code `not_found` when Civitai does not
know the file (the info file keeps `"lookup": "not_found"` so a client can skip it later), `404` with code `no_lora`
when the LoRA is not there, `502` when Civitai or Hugging Face cannot be reached, answers an error (`429`, `5xx`; for
Civitai also `401` and `403`, where a token may help) or sends something that is not JSON, and `503` when the app is
ending. A lookup can take a minute for a large file. A download into `loras` writes `source` (and the Civitai
version) into the info file and runs the lookup by itself when it is done; a failure there is only logged.

### Model info

A model file has the same as a LoRA (since 1.8.6): an info file `<name>.json` next to it in `/data/PS5SD/models`, a
preview `<name>.preview.<ext>`, and the same routes under `models/`:

- `GET`, `POST /ps5sd/v1/app/models/info/<path>`: as [LoRA info](#lora-info). `<path>` is the entry's `model_path`
  from `GET /ps5sd/v1/app/models`. A model has no use for `trigger`, `triggers` and `weight`; they are there only
  when Civitai lists words. A file that the starter catalog downloads shows the catalog's link as `source` until its
  info file names one.
- `GET`, `POST /ps5sd/v1/app/models/preview/<path>`: the preview, and an example picture as the preview.
- `POST /ps5sd/v1/app/models/lookup/<path>`: the lookup in the same order as a LoRA's. Hugging Face is asked by the
  info file's `source`, else by the catalog's link, so a model from the catalog needs no hash. From Hugging Face
  the title also reads the model card (`README.md`) as the description: the YAML header, code, tables and
  pictures go, at most 2000 characters. Without a Civitai version or a Hugging Face link the console hashes the
  whole file first, which takes a while for a model of many GB; the answer waits for it. `404` with code
  `no_model` when the file is not there.

A download into the models folder from a link (not the catalog) writes `source` into the info file and runs the
lookup by itself when the link names a Civitai version or a Hugging Face repository; that lookup never hashes the
file. Deleting the model (`DELETE /ps5sd/v1/app/models/<id>`) deletes its info file and preview too.

#### Trigger words

A LoRA's trigger words are a list of items (a word or a phrase), each on or off, with a mode for what `__lora__`
puts in for each image. They are kept in the info file:

```json
{ "activation text": "pixel art, pixelated",
  "ps5sd": { "triggers": [ { "text": "pixel art", "on": true }, { "text": "pixelated", "on": false } ],
             "trigger_mode": "all", "trigger_count": 2 } }
```

- An item is 1 to 200 bytes after trimming, with no line break. At most 100 items. The same text twice (any
  case) is kept once.
- `activation text` is always the texts of all items joined with `, `, so A1111 and older versions see every word.
- A file with no `ps5sd.triggers` (one from 1.8.0 or from A1111): the list is `activation text` split at commas,
  each item on. It is written as a list only when something changes it.
- `trigger_mode` is `all` (default), `one` or `some`. `trigger_count` is 1 to 20 (default 2); `some` uses it.
- `GET` always has `triggers`, `trigger_mode` and `trigger_count` (an empty list and the defaults when there are
  none). `GET /ps5sd/v1/app/loras` has them for a LoRA that has words.
- `POST` takes `triggers` (strings, which are on, or `{"text", "on"}`; the list is replaced; `[]` clears it),
  `trigger_mode` and `trigger_count`, each alone or together. `trigger` (a string) still works: it becomes the list,
  split at commas, all on. When both come, `triggers` wins. A bad value is a `400` and nothing changes.

### Saved presets

A saved preset is a model with other settings: a preset file with `# base: <id>` (see
[MODELS.md](MODELS.md#presets-models-of-several-files-and-options)). The web UI's Models tab and its Save as preset box use these.

| Route | |
|---|---|
| `POST /ps5sd/v1/app/presets` | `{"name": "Portrait fast", "base": "<model id>", "defaults": {"width": "832", "height": "1216", "steps": "10", "cfg": "6", "sampler": "dpm++2m", "scheduler": "ays", "clip_skip": "2", "loras": "detail.safetensors:0.8", "hires_scale": "1.5", "hires_steps": "0", "hires_denoise": "0.5", "hires_upscaler": "Latent"}}`: `201`, the library plus `"id"` of the new preset. It takes the model's arguments and its prompt starters from `base` (the loaded model when it is left out; the base's own base when that is a saved preset too). The id comes from the name. `400` for a name of more than one line or 100 characters, a key that is not one of these, or a value with a space or another character than letters, digits and `. _ + - : , / %`. A name with others goes in percent-encoded (`"loras": "my%20style.safetensors:0.8"`; [MODELS.md](MODELS.md#presets-models-of-several-files-and-options)) |
| `POST /ps5sd/v1/app/presets` | since 1.8.4 `{"name": "Krea 2 Turbo", "text": "<the preset file>"}`: a new preset from its text, as the web UI's Make a preset writes it: `201`, the library plus `"id"`. The id comes from the name. `400` for a name as above, a text over 64 KB, or one that names no model |
| `GET /ps5sd/v1/app/presets/<id>` | `{"id", "text"}`: the preset file as it is |
| `POST /ps5sd/v1/app/presets/<id>` | `{"text": "..."}`: replaces the file (at most 64 KB, it must name a model); the answer is the library. Changed options count from the next load of that preset. Since 0.9.13 `{"defaults": {"steps": "8", ...}}` (the keys of `POST presets`) replaces only the preset's `# defaults:` line, and the rest of the file stays; `{}` removes the line. For the loaded preset the new settings are the API's defaults at once. `400` for a key or value a preset cannot keep, `404` for no such preset |
| `DELETE /ps5sd/v1/app/presets/<id>` | deletes a saved preset's file, never a model file. `409` when it is in use, or when the preset is a model itself (no `base`; delete it with `DELETE models/<id>`) |

```sh
curl http://<console>:7860/ps5sd/v1/app/models
curl -X POST http://<console>:7860/ps5sd/v1/app/models/active -d '{"id": "sdxl-base"}'
curl -X DELETE http://<console>:7860/ps5sd/v1/app/models/sd-turbo
```

## Downloading models

The downloader runs on its own threads. It keeps going while the server switches models, and its queue
survives a restart of the title (`/data/PS5SD/downloads.json`).

| Route | |
|---|---|
| `GET /ps5sd/v1/app/catalog` | the recommended models: `{"entries": [...]}`, each with its files, its size and `installed` |
| `POST /ps5sd/v1/app/downloads` | `{"catalog": "<id>"}`: fetch a catalog entry; its preset is written once every file is there |
| `POST /ps5sd/v1/app/downloads` | `{"url": "...", "dest": "<path under models/>", "kind": "models"}`: fetch one file; `"kind": "loras"` puts it into `loras/` (a file name, no folders). Without `kind`, a Civitai LoRA (model type LORA, LoCon or DoRA) goes to `loras/`, anything else to `models/` |
| `GET /ps5sd/v1/app/downloads` | the queue, oldest first: state, bytes, speed, `error`. A running download's `error` is a note: it waits and tries again, for example after HTTP 429 (Civitai and Hugging Face limit downloads now and then). A failed download's is the reason |
| `DELETE /ps5sd/v1/app/downloads/<id>` | cancel a download, or remove a finished one from the list |
| `POST /ps5sd/v1/app/downloads/<id>/retry` | resume a failed or cancelled download from its `.part` file |
| `POST /ps5sd/v1/app/downloads/clear` | remove the finished downloads from the list |
| `POST /ps5sd/v1/app/hf/search` | `{"q": "...", "limit": 20}`: search Hugging Face for model files |
| `GET /ps5sd/v1/app/tokens` | `{"huggingface": true, "civitai": false}`: whether a token file is there. The token is never sent |
| `POST /ps5sd/v1/app/tokens` | `{"civitai": "<token>"}` and/or `{"huggingface": "<token>"}`: write a token file; `""` deletes it. The answer is as `GET` gives it. A token is at most 200 letters, digits and `-_.` (`400` otherwise) |

A Hugging Face or Civitai token for gated models goes in `/data/PS5SD/hf-token.txt` or
`/data/PS5SD/civitai-token.txt`; `POST /ps5sd/v1/app/tokens` writes them. A Civitai link on `civitai.red` (or
`www.civitai.red`) is taken as the same link on `civitai.com`. A finished download into `loras` is looked up
(see [LoRA info](#lora-info)).

A download fails at once when it does not fit: its size plus 1 GiB must be free on the drive it goes to. Its `error` then
says so, for example "Not enough space on the console: it needs 7.3 GB, 5.1 GB are free."

### Storage

| Route | |
|---|---|
| `GET /ps5sd/v1/app/storage` | `{"console": {"path": "/data", "free": 88116887552}, "used": {"models": ..., "loras": ..., "gallery": ..., "upscalers": ..., "presets": ...}, "usb": [{"id": "usb0", "path": "/mnt/usb0", "free": 15370747904}], "models_on": {"drive": "console", "path": "/data/PS5SD", "there": true}, "loras_on": {"drive": "console", "path": "/data/PS5SD", "there": true}, "drives": [{"id": "console", "kind": "console", "path": "/data", "free": ..., "has": ["models", "loras", "presets"]}, {"id": "usb1", "kind": "usb", "path": "/mnt/usb1", "free": ..., "has": ["loras", "presets"]}]}`, in bytes |
| `POST /ps5sd/v1/app/storage/move` | `{"to": "ext1"}`: moves the models and the LoRAs to that drive (below). `"what": ["loras"]` moves only the LoRAs, `["models"]` only the models. `202` with the state as `GET` gives it |
| `POST /ps5sd/v1/app/storage/copy` | `{"to": "usb1"}`: copies the models, the LoRAs and the presets to that drive, as a backup (below). `"what"` picks some of them, for example `["loras", "presets"]`. `202` with the state |
| `POST /ps5sd/v1/app/storage/restore` | `{"from": "usb1"}`: loads a copy on that drive back (below). `"what"` picks some of it. `202` with the state |
| `GET /ps5sd/v1/app/storage/move` | the last move, copy or load: `{"state": "idle", "mode": "move", "from": "", "to": "", "what": [], "file": "", "error": "", "warning": "", "files_total": 0, "files_done": 0, "skipped": 0, "bytes_total": 0, "bytes_done": 0, "seconds": 0}`. `GET storage/copy` and `GET storage/restore` give the same |
| `DELETE /ps5sd/v1/app/storage/move` | stops a move, a copy or a load while it copies; `200` with the state. `DELETE storage/copy` and `DELETE storage/restore` do the same |

- `free` comes from ftpsrv (its `AVBL`): the title cannot read it itself. It is `null` when no FTP server
  answers. There is no total for the same reason.
- `used` is what the folders hold; the sizes are kept for 30 s. `models` and `loras` are the folders where
  the models and the LoRAs are now. `presets` is `/data/PS5SD/presets`.
- `usb` lists the USB drives that are plugged in (`/mnt/usb0` to `/mnt/usb7`).
- `drives` lists every place the models and LoRAs can be: the console (`/data`), extended storage that is
  mounted (`/mnt/ext1`: the M.2 SSD; `/mnt/ext0`: a USB drive the PS5 formatted as extended storage) and
  the USB drives. `kind` is `console`, `extended` or `usb`. `has` lists the folders in `PS5SD` on that
  drive that hold a file: `models`, `loras`, `presets`. On the drive the models or LoRAs are on, that is
  the folder in use; on another drive, it is a copy (or what a move left there).
- `models_on` says where the models are (`<path>/models`), and `loras_on` where the LoRAs are
  (`<path>/loras`). The two can be on different drives. `there` is `false` when that drive is not mounted.
  Its list is empty then, and uploads and changes to what is on it answer 409 until the drive is back or
  the files are moved to another drive. A download waits while the drive it goes to is gone; a new one is
  refused (409) only when both drives are gone.

#### Moving the models and LoRAs

`POST storage/move` moves both folders, with every file in them (presets, upscalers, embeddings and the
gallery stay on the console). With `what` it moves one of them: `["loras"]` for the LoRAs, `["models"]` for
the models, so the LoRAs can be on a USB drive while the models stay where they are. A folder that is on
`to` already is left out. It:

1. unloads the model (`state` `preparing`; no images can be made until the move is over),
2. checks the space: the files to copy plus 1 GiB must be free on the drive,
3. copies each file through ftpsrv as `<name>.part`, renames it and checks its size (`copying`),
4. switches to the new folders and writes `/data/PS5SD/storage.txt` (the models' drive, and on a second
   line the LoRAs' drive when it is another one),
5. deletes the old copies (`deleting`), and empty folders,
6. loads the model again, from its new place (`done`).

- A file of 16 MiB or more that is on the drive already with the same size is read and compared with the
  one that moves, since that one is deleted afterwards. With the same bytes it is not copied again
  (`skipped`). With other bytes, the one that moves is copied over it. Smaller files (info, pictures) are
  always copied. `bytes_total` counts the files to copy and the ones to compare; a file that differs counts
  with what was read of it, and then with its copy.
- Before 1.12.1 the same size was enough: a file of the same name and size with other bytes stayed on the
  drive, and the one that moved was deleted.
- A failure or a `DELETE` before step 4 leaves the models where they were (`failed` with `error`, or
  `cancelled`). The files copied so far stay on the drive, and the next move compares them and skips them.
- Old copies that could not be deleted are named in `warning`.
- `to` is `console`, `ext0`, `ext1` or `usb0` to `usb7`. A USB drive must be exFAT: FAT32 holds no file of
  4 GB or more, and the error says so.
- With the drive that holds a folder gone (`there` `false`), a move copies nothing of it and only switches
  to the folder on `to`.
- In the state, `what` lists what the move moves (`models`, `loras`), and `from` is the drive of the first
  of them.
- Answers: `400` `invalid_request` for a drive that is not one of these, has nothing mounted, or holds
  everything that was asked for already, and for a `what` that is empty or names something else; `409`
  `conflict` while a move runs, an image job is queued or running, or a download is queued
  or running; `409` `switching` during a model switch.
- During a move, model switches, downloads, uploads to `models` and `loras`, and changes to models and
  LoRAs (delete, info, preview, lookup) answer `409` `conflict`.
- Measured on the console: 152.7 GB moved to the M.2 in about 12 minutes (150 to 300 MB/s); about 85 MB/s
  go to `/data`. A USB drive the PS5 formatted as extended storage (`ext0`) takes and gives about 72 MB/s:
  17.8 GB of LoRAs in about 4 minutes.

#### Copying them to a drive, and loading them back

`POST storage/copy` makes a backup on another drive, for example a USB stick. It copies the folders to
`PS5SD/models`, `PS5SD/loras` and `PS5SD/presets` on `to`: the same folders a move uses. Without `what` it
takes all three. Nothing changes where the files are now: the model stays loaded, and the app goes on
using its folders.

- A file of 16 MiB or more that is on the drive already with the same size is not copied again
  (`skipped`). Smaller files are always copied, so a changed preset is copied again.
- A copy deletes nothing, so it does not compare the bytes: a large file that changed but kept its size
  is not copied again.
- A file that was deleted on the console stays in the copy.
- `.part` files (a download that is not done) are not copied.
- A folder that is on `to` already is left out: the LoRAs on `usb1` cannot be copied to `usb1`.
- There is no `deleting` step: after `copying` the state is `done`.

`POST storage/restore` loads a copy back. It copies the files of `PS5SD/models`, `PS5SD/loras` and
`PS5SD/presets` on `from` into the folders the app uses now; presets go to the console.

- It never overwrites a file: one that is there already, whatever its size, is skipped.
- Without `what` it loads each folder `from` has a copy of, apart from the ones that are in use on `from`.
- To use a copy where it is instead, move to that drive (`POST storage/move` with `{"to": "usb1"}`). That
  is a move: the large files there are compared and skipped when they are the same, the small ones are
  copied again, the app switches to the drive, and the files on the console are deleted. The drive then
  holds the only copy.

For both:

- `mode` in the state is `copy` or `restore`; for a move it is `move`. `from` is the drive the files come
  from, `to` the drive they go to (for a load back, the drive of the first folder in `what`).
- It first checks the space, as a move does: the files to copy plus 1 GiB must be free on each drive
  they go to (`state` `preparing`).
- Image jobs and model switches go on. Downloads, uploads to `models` and `loras`, and changes to models and
  LoRAs answer `409` `conflict` until it is done.
- A failure or a `DELETE` stops it. The files copied so far stay.
- Answers: `400` `invalid_request` for a drive that is not one of these or has nothing mounted, for a
  folder that is on `to` already (a copy), for a drive without a copy of what was asked for (a load back),
  and for a `what` that names something else; `409` `conflict` while a move, copy or load runs, a download
  is queued or running, a file is uploaded, or the drive of a folder in `what` is not there.

## Uploading files

`PUT /ps5sd/v1/app/uploads/<folder>/<name>` with the file as the body puts a file from the client
onto the console. The web UI's Models tab uses it.

| Folder | Name |
|---|---|
| `models` | a `.gguf`, `.safetensors`, `.ckpt` or `.sft` file, optionally in subfolders (`vae/my-vae.safetensors`) |
| `loras`, `embeddings` | a model file name, no subfolders |
| `presets` | `<id>.txt`, at most 64 KB |
| `upscalers` | a `.pth`, `.pt`, `.safetensors` or `.gguf` file, no subfolders |
| `tags` | a `.csv` or `.txt` tag file for the prompt's tag completion (below), at most 64 MB |

- The body is passed on to ftpsrv as it arrives, so the file size is not limited by memory. Without
  ftpsrv the title writes the file itself, which slows down after about 1.4 GB.
- The file is written as `<name>.part` and renamed once all of it is there. If the upload breaks
  off, the `.part` is removed.
- Answers:
  - 200 `{"kind", "name", "bytes", "through_ftpsrv"}`
  - 400 for a name that is not allowed, or a body that broke off or differs from its
    `Content-Length`
  - 409 when the file is already there or is being uploaded; delete it first or use another name
  - 413 when a preset is over 64 KB or a tag file over 64 MB
  - 500 when the file could not be written
  - 507 when the storage is full
- Measured: a 3 GB file from a PC over wired gigabit in 36.5 s (82 MB/s).

```sh
curl -T myModel.safetensors http://<console>:7860/ps5sd/v1/app/uploads/models/myModel.safetensors
curl -T my-model.txt http://<console>:7860/ps5sd/v1/app/uploads/presets/my-model.txt
```

## Tag completion

The prompt fields of the web UI suggest tags while you type, from the tag files in `/data/PS5SD/tags`.
PS5SD brings none: put a `.csv` there in the format of
[a1111-sd-webui-tagcomplete](https://github.com/DominikDoom/a1111-sd-webui-tagcomplete) (`name,type,count,"aliases"`,
a tag a line; its `danbooru.csv` works as it is), or a `.txt` with a tag a line, through Upload or FTP.

| Route | |
|---|---|
| `GET /ps5sd/v1/app/tags` | `{"files": ["danbooru.csv"], "tags": 100231}`: the tag files and how many tags they hold |
| `POST /ps5sd/v1/app/tags` | `{"q": "long h", "limit": 8}`: `{"tags": [{"tag": "long hair", "count": 4350000, "alias": ""}]}`, the tags (at most `limit`, 50 the most) whose name or one of whose aliases starts with `q` (at least 2 characters; spaces and underscores count the same, any case), the most used first. `tag` is as the prompt takes it: underscores as spaces, parentheses escaped (`\(style\)`); `alias` is the alias that matched, `""` when the name did |

The files are read on the first request and again when they change.

## Prompt history

The web UI's **History** button at the prompt lists the last 50 prompts, each with its negative prompt and
the model that was loaded. They are kept on the console, in `/data/PS5SD/prompts.json`, so every browser
and device sees the same list. The page adds a prompt when a run starts, and not again while it is the
newest. A prompt with a wildcard (see below) is kept as typed, not as one run expanded it.

| Route | |
|---|---|
| `GET /ps5sd/v1/app/prompts` | `{"prompts": [{"id": 12, "prompt": "a red fox", "negative": "blurry", "model": "SDXL Base 1.0", "time": 1790000000}]}`, the newest first, at most 50. `time` is in seconds since 1970 |
| `POST /ps5sd/v1/app/prompts` | `{"prompt": "...", "negative": "...", "model": "..."}`: puts a prompt at the front (`negative` and `model` are optional). Spaces at the ends are cut. One that is there already (the same three texts) moves to the front with its id; when it is the newest already, nothing changes. `201` with the entry as kept; `400` for an empty prompt, a prompt or negative prompt over 8000 bytes, or a model over 200 bytes. The list keeps 50 entries, the oldest go |
| `DELETE /ps5sd/v1/app/prompts/<id>` | removes one entry: `{"deleted": <id>}`; `404` when no entry has that id |
| `DELETE /ps5sd/v1/app/prompts` | empties the list: `{"deleted": <how many>}` |

## Prompt collections

A collection ("prompt book") is a named list of entries. An entry is a whole prompt, with an optional negative
prompt, or a few words. The web UI's **Collections** tab and **Save prompt** button use them, and so can any
client. They are kept on the console, in `/data/PS5SD/promptbooks.json`, for every model and every browser.

- A name is 1 to 40 letters, digits, `-` and `_`. It is unique without regard to case: `People` and `people`
  are one collection, and it keeps the spelling it was made with. In a path, the name matches without regard
  to case. `lora` (any case) is reserved for `__lora__`.
- An entry has `prompt` (1 to 8000 bytes after trimming) and `negative` (0 to 8000 bytes), and an `id` that is
  unique in its collection and never used again there.
- At most 200 collections, and 2000 entries in one. A write that would pass a limit is `400` with the code
  `too_many`.
- A book is `{"name", "time", "entries": [{"id", "prompt", "negative"}]}`. `time` is the last change, in
  seconds since 1970. The books are in the order they were made, the entries in the user's order.

| Route | |
|---|---|
| `GET /ps5sd/v1/app/promptbooks` | `{"books": [<book>, ...]}`, each with all its entries |
| `POST /ps5sd/v1/app/promptbooks` | `{"name": "people", "entries": [{"prompt": "...", "negative": "..."}]}` (`entries` is optional): makes a collection. `201` with it; `409` when the name is taken |
| `GET /ps5sd/v1/app/promptbooks/<name>` | one book; `404` |
| `POST /ps5sd/v1/app/promptbooks/<name>` | `{"name": "<new>"}` and/or `{"entries": [...]}`: renames it and/or replaces its entries (the new ids count from 1). `200` with the book; `404`; `409` when the new name is taken. Nothing changes when one part is refused |
| `DELETE /ps5sd/v1/app/promptbooks/<name>` | `{"deleted": "<name>"}`; `404` |
| `POST /ps5sd/v1/app/promptbooks/<name>/entries` | `{"prompt": "...", "negative": "..."}`: adds an entry at the end, and makes the collection when it is not there, so saving a prompt to `saved` is one call. `201` with the entry. The same prompt and negative prompt there already: `200` with that entry, nothing added |
| `POST /ps5sd/v1/app/promptbooks/<name>/entries/<id>` | `{"prompt": "..."}` and/or `{"negative": "..."}`: changes an entry. `200` with it; `404` |
| `DELETE /ps5sd/v1/app/promptbooks/<name>/entries/<id>` | `{"deleted": <id>}`; `404` |

A body that is not a JSON object, a field of the wrong type, an empty prompt or a bad name is `400`.

```sh
curl -X POST http://10.0.0.101:7860/ps5sd/v1/app/promptbooks/saved/entries \
  -H 'Content-Type: application/json' \
  -d '{"prompt": "portrait of an old fisherman, soft light", "negative": "blurry"}'
```

### Expand a prompt

`POST /ps5sd/v1/app/prompts/expand` does what the web UI does before it sends a job: it expands `{a|b}`,
`__name__`, `__lora__` and `__lora:NAME__` (see [Wildcards](#wildcards)), so an API client gets the same prompts.

```json
{ "prompt": "__lora__, portrait of __people__, {red|blue} coat", "negative_prompt": "__bad__",
  "lora": [ { "path": "style/pixel-art-xl.safetensors", "multiplier": 0.8 } ], "count": 4, "seed": 42 }
```

- `prompt` is required (1 to 8000 bytes). `negative_prompt` is optional.
- `count` is 1 to 100 (default 1). Each item is picked anew.
- `seed` is optional, a whole number. The same seed, collections and LoRAs give the same items. Without it, the
  picks are random.
- `lora` names the LoRAs for `__lora__`, in the shape img_gen takes (`[{"path", "multiplier"}]`; plain path
  strings work too; a multiplier of 0 is off). Without `lora`, the LoRAs named in the prompt's
  `<lora:NAME:weight>` tags count; the tags stay in the text. A LoRA's trigger words are the list in its info,
  by its mode (see [Trigger words](#trigger-words)), picked anew for each image. A LoRA that is not there, or has
  no words that are on, adds nothing.
- An item of `lora` may also carry `triggers` (strings: exactly these items, all on), `trigger_mode` and
  `trigger_count`. They replace the stored ones for this call only, nothing is saved. A bad value is a `400`.
  They hold for a `__lora:NAME__` of that LoRA too.
- Answer `200`:

  ```json
  { "template": "__lora__, portrait of __people__, {red|blue} coat", "negative_template": "__bad__",
    "items": [ { "prompt": "pixel art, portrait of an old fisherman, red coat", "negative_prompt": "lowres" } ],
    "unknown": [ "bad" ] }
  ```

  `items` has `count` entries. `unknown` lists the `__name__`s that matched no collection with entries, and a
  `__lora:NAME__` that matched no LoRA as `lora:NAME`; they stay as typed. A bad body is `400`.
- A prompt that is exactly one `__name__` also takes that entry's negative prompt, in front of the
  `negative_prompt` you sent.
- `books` (a list of 1 to 200 collection names) instead of `prompt`: each item is a random entry of these
  collections together, expanded as above. This is the web UI's **Random prompt for each image**. Every entry
  is as likely as any other, and a name given twice counts once. The entry's negative prompt comes first, then
  the `negative_prompt` you sent. `__lora__` takes the LoRAs of `lora` (there is no prompt to read tags from).
  Each item has its own `template` and `negative_template` (the entry's prompt, and its negative prompt then
  yours), and the answer has no top-level ones. A name without a collection goes to `unknown`. `prompt` and
  `books` together, or collections without entries, are a `400`.

  ```json
  { "books": ["portraits", "places"], "negative_prompt": "lowres", "count": 2 }
  ```

  ```json
  { "items": [ { "prompt": "an old fisherman, red coat", "negative_prompt": "lowres",
                 "template": "an old fisherman, {red|blue} coat", "negative_template": "lowres" } ],
    "unknown": [] }
  ```

To make images from it, send each item to img_gen with `template` and `negative_template`, so the image
keeps the template. The saved image has `Template: ...` and `Negative Template: ...` in its parameters, and
`template` and `negative_template` in the `ps5sd` part of the JSON at the end. A `negative_template` that is
sent is always written, an empty one as `""`, so a reader can tell an empty negative prompt from no template
information; `template` is written when it is not empty. Each is at most 8000 bytes (`400` otherwise; the
same for vid_gen). Without the fields the parameters are as before (see [sd-server's own API](#sd-servers-own-api)):

```python
import requests
base = "http://10.0.0.101:7860"
x = requests.post(base + "/ps5sd/v1/app/prompts/expand",
                  json={"prompt": "portrait of __people__, {red|blue} coat", "count": 4}).json()
for item in x["items"]:
    requests.post(base + "/sdcpp/v1/img_gen", json={
        "prompt": item["prompt"], "negative_prompt": item["negative_prompt"],
        "template": x["template"], "negative_template": x["negative_template"],
        "width": 512, "height": 512})
```

### Wildcards

In the web UI's prompt, `{red|blue|green}` picks one option for each image. The page expands it before
it sends a job, so the server and every API client only see a plain prompt, and the image's metadata
keeps the expanded one. A run of several images (the count next to Generate) is made one job after
the other, each with its own pick; while something runs, the same count queues one job per image. A brace
without a `|` stays as it is. The server does not know wildcards: a client that wants them expands
them itself.

`__name__` is a random entry of the collection `name` (see [Prompt collections](#prompt-collections)), picked
anew for each image, and `__lora__` is the trigger words of the picked LoRAs. An entry may hold `{a|b}` and
other `__names__`; up to 8 passes are made, so an entry that names its own collection stops there. A
`__name__` without a collection stays as typed. The web UI expands `__name__` and `__lora__` in the page, not
the server, the same as `{a|b}`: img_gen sees a plain prompt. A client that wants them calls
`POST /ps5sd/v1/app/prompts/expand`, which uses the same rules.

A LoRA's words for one image are the items of its list that are on (see [Trigger words](#trigger-words)):
mode `all` puts in all of them, `one` one at random, `some` `trigger_count` different ones at random, in list
order. None on: nothing. The words are joined with `, `. Picks are made for each image like `{a|b}`; the
`seed` of the expand route makes them repeat.

`__lora:NAME__` puts in only the words of that LoRA, by the same rule. NAME is the LoRA's path under the loras
folder without its extension (`style/pixel-art-xl`), or its file name without the extension (`pixel-art-xl`),
in any case; the path wins when both match different LoRAs. It works for any installed LoRA, picked or not,
and does not add the LoRA to the job. NAME may hold any character but a line break, and neither starts nor
ends with a space or `_`; the first `__` ends it. A NAME that matches no LoRA stays as typed. `__lora__` is put
in last, and leaves out the LoRAs that a `__lora:NAME__` of the same prompt names, also one that came in with
a collection's entry. Like `__lora__`, it is put in only in the positive prompt.

## Jobs: queue and cancel

| Route | |
|---|---|
| `GET /ps5sd/v1/jobs` | the queued and running async jobs: `{"jobs": [{"id", "status", "queue_position", "prompt", ...}]}` |
| `POST /ps5sd/v1/jobs/cancel` | cancel every queued job and stop the one that runs: `{"cancelled_queued": n, "interrupted": true}` |
| `POST /sdcpp/v1/jobs/<id>/cancel` | cancel one job: a queued one at once (`200`); a running one stops after the current step (`202`, then status `cancelled`) |
| `POST /sdapi/v1/interrupt` | A1111: stop the generation that runs, whichever API started it (`/sdapi/v1/skip` does the same) |

A stopped generation returns no image. A synchronous request (`txt2img`, `/v1/images/generations`)
answers with an error.

## Events: progress without polling

`GET /ps5sd/v1/events` is a stream of [server-sent events](https://html.spec.whatwg.org/multipage/server-sent-events.html)
(`text/event-stream`), since 0.9.15: the jobs and their progress as they change, instead of polling
`GET /ps5sd/v1/jobs` and `GET /sdcpp/v1/jobs/<id>`. A browser reads it with `EventSource`; the cookie of
the web UI's login counts, so the page needs no header.

| Event | Data | When |
|---|---|---|
| `jobs` | `{"jobs": [...]}`: the queued and generating jobs, as `GET /ps5sd/v1/jobs` lists them, with `repeat` (`total`, `done`) for a job with `repeat` | when the stream opens, and whenever the list changes |
| `progress` | `{"job", "kind", "step", "steps", "seconds_per_step", "eta_seconds"}` | a step is done; at most four a second |
| `job` | `{"id", "kind", "status", "completed", "error", "saved"}` | a job ended: `status` is `completed`, `failed` or `cancelled`, `error` as a failed job has it (else `null`), `saved` the gallery files of a job with `repeat` |
| `model` | `{"active", "loaded", "switching", "standby", "load_error"}`, as `GET /ps5sd/v1/app/models` has them | when the stream opens, and whenever they change: a switch begins, the model is unloaded, the new one is loaded or failed (since 0.9.16; not with `?job=`) |
| `: ping` | a comment, no data | every 15 s without another event, so a proxy keeps the stream open |

- `progress` counts the steps of what runs now, and sd.cpp counts every phase from 1: loading the weights
  (the first run after a model is loaded), the sampling, the decoding of the tiles, an upscale. `eta_seconds`
  is the time left of that phase. `job` is the job's id, `null` for a synchronous request (`txt2img`,
  `/v1/images/generations`).
- A job's images or video are not in the stream: get them with `GET /sdcpp/v1/jobs/<id>` after its `job`
  event.
- `?job=<id>` sends only what concerns that job and ends the stream after its `job` event, at once when the
  job has ended already; `404` when there is no such job.
- A change shows at most a second late.
- At most four streams are open at once; a fifth gets `429` with the code `too_many_streams`. Close a stream
  you no longer read.
- The stream ends when the title closes. Since 0.9.16 it stays open during a model switch.

```sh
curl -N http://<console>:7860/ps5sd/v1/events
```

```text
event: jobs
data: {"jobs":[{"id":"job_6ae113d7_00000000","kind":"img_gen","status":"generating","prompt":"a red apple",...}]}

event: progress
data: {"job":"job_6ae113d7_00000000","kind":"img_gen","step":2,"steps":3,"seconds_per_step":4.769,"eta_seconds":4.769}

event: job
data: {"id":"job_6ae113d7_00000000","kind":"img_gen","status":"completed","completed":1793135601,"error":null}
```

## The AUTOMATIC1111 API

| Route | |
|---|---|
| `POST /sdapi/v1/txt2img`, `POST /sdapi/v1/img2img` | generate; the answer has `images` as base64 PNG |
| `GET /sdapi/v1/sd-models` | the models that can be loaded; `title` is the entry id. A saved preset is settings on a model, not a model, so it is not listed; `sd_model_checkpoint` still takes its id |
| `GET /sdapi/v1/options` | `{"sd_model_checkpoint": "<id>"}`: the loaded model, or the one a switch is loading |
| `POST /sdapi/v1/options` | `{"sd_model_checkpoint": "<id or name>"}` switches the model and answers `200 {}` once it has loaded, as A1111 does (since 0.9.16); the other options are ignored |
| `GET /sdapi/v1/samplers`, `/schedulers`, `/loras`, `/upscalers`, `/latent-upscale-modes` | lists |
| `GET /sdapi/v1/progress` | an A1111-shaped progress answer |

These differ from A1111:

- `txt2img` without `width` and `height` makes the server's default size (the loaded preset's, or
  `-W`/`-H` of `server-args.txt`), 512x512 only when there is none. A request that names one takes the
  other from the default too. `img2img` without a size keeps the size of its image.
- `POST /sdapi/v1/options` that switches the model waits until it has loaded, at most 10 minutes
  (`504 timeout`). A model that does not load answers `500 load_failed` with the reason; the server is then
  back on the last model that worked. Before 0.9.16 it answered at once.
- In standby the routes that need a model answer `503` with the code `standby` (see [Standby](#standby-no-model)).
- LoRAs go in a `lora` field, `[{"path": "<path as /sdapi/v1/loras lists it>", "multiplier": 1.0}]`,
  not as `<lora:name:1>` in the prompt: sd-server leaves such tags out. `POST /sdcpp/v1/img_gen` takes
  the same field. A path that is not in `/data/PS5SD/loras` fails the request.

```sh
curl http://<console>:7860/sdapi/v1/txt2img -d '{"prompt": "a lighthouse at dusk", "steps": 16, "cfg_scale": 1, "width": 1024, "height": 1024}'
curl -X POST http://<console>:7860/sdapi/v1/options -d '{"sd_model_checkpoint": "flux3-klein-q4"}'
curl http://<console>:7860/sdapi/v1/txt2img -d '{"prompt": "a lighthouse at dusk", "steps": 6, "cfg_scale": 1.5, "sampler_name": "lcm", "width": 1024, "height": 1024, "lora": [{"path": "lcm-lora-sdxl.safetensors", "multiplier": 1}]}'
```

## The OpenAI API

| Route | |
|---|---|
| `GET /v1/models` | the models that can be loaded (not the saved presets), as `{"object": "list", "data": [{"id": "<id>"}]}` |
| `POST /v1/images/generations` | generate; `b64_json` in the answer |
| `POST /v1/images/edits` | image to image |

The `model` of a request (a field of the JSON body, or of `/v1/images/edits`' form) picks the model, since
0.9.16:

- the id or the name of a model of the library (as `GET /v1/models` lists them, or a saved preset): the
  console switches to it and runs the request once it has loaded. The request waits for that (at most 10
  minutes), as for `POST /sdapi/v1/options`, with the same errors.
- any other name, such as the `dall-e-3` or `gpt-image-1` that OpenAI clients send: the loaded model
  answers.

## sd-server's own API

| Route | |
|---|---|
| `GET /sdcpp/v1/capabilities` | the defaults and what the server supports; `model.ref_image_preset` names how the loaded model takes reference images (see [Edit by the prompt](#edit-by-the-prompt)) |
| `POST /sdcpp/v1/img_gen` | queue an image job: `202 {"id", "status", ...}`; `429` `queue_full` when the queue is full |
| `POST /sdcpp/v1/vid_gen` | queue a video job (video models only) |
| `POST /sdcpp/v1/txt_gen` | since 1.11.0: queue a text job, written by the loaded model's text encoder; see [Text from the text encoder](#text-from-the-text-encoder) |
| `GET /sdcpp/v1/jobs/<id>` | the job: `status` is `queued`, `generating`, `completed`, `failed` or `cancelled`; the images, or the video, are in `result` |
| `POST /sdcpp/v1/jobs/<id>/cancel` | cancel it; see "Jobs" above |
| `POST /sdcpp/v1/upscale` | upscale an image with an upscaler model; see "Hires fix and upscaling" |

A failed job says why in `error`: `{"code": "out_of_memory", "message": "Not enough memory on the console for
this run. ..."}` when the console ran out of memory (a smaller size, fewer images or frames, a lower hires scale
or a smaller model fits), otherwise the code `generation_failed` and `Generation failed: ` with the server's
last error. The A1111 and OpenAI routes answer `500` with the same `error` (the code `cancelled` and the
message `Cancelled` after `POST /sdapi/v1/interrupt`); a cancelled job stays `cancelled`.

A run whose LoRAs leave too little memory does not start. On a quantized model (a GGUF, or a checkpoint
loaded with `--type`) a LoRA stays in memory next to the weights for the whole run. When the model's weights
and the LoRAs leave less than 4 GiB of the console's memory, the job fails at once with the code
`out_of_memory` and a message with the sizes, for example "... With this model, LoRAs of up to 0.7 GB together
fit." It is not tried again. `POST /ps5sd/v1/app/fit` says the same before the run.

Several images in one job: `"batch_count": n` on `img_gen` (`"batch_size"` on `/sdapi/v1/txt2img`,
`"n"` on `/v1/images/generations`), up to `limits.max_batch_count` of the capabilities (8). The images
are made one after the other with the seeds `seed`, `seed + 1`, ...; while the job runs,
`preview.pass` says which of them is being sampled (1 for the first). Every image is saved to the
gallery.

Many images from one request: `"repeat": n` on `img_gen` runs the same request n times, one after the other
(1 to 100000, 1 by default; `limits.max_repeat` of the capabilities). Each run makes its `batch_count`
images. Each run is saved to the gallery as it is done, and it has its own activity entry. A named `seed`
(0 or more) counts up by `batch_count` per run. Without one, or with a negative one, every run gets a new
random seed. The job's `result` has the images of the last run only. While the job runs, `repeat` shows
`total`, `done` (the runs finished so far) and `saved` (the gallery file names so far, the last 50); it is
there when `repeat` is more than 1. A cancel stops the job before the next run: the images already saved
stay in the gallery, and the job ends `cancelled`. A run that makes no image ends the job as `failed`.

**Video**: `POST /sdcpp/v1/vid_gen` takes the `img_gen` fields and two more, `video_frames` (4n+1: 5 to 81,
the most measured) and `fps`. `output_format` is `webm` (the default), `webp` (animated WebP) or `avi` (MJPEG). Leave out `flow_shift` and `vae_tiling_params` to take the
loaded preset's (`"sample_params": {"flow_shift": 5}` sets it for one run). With a model that starts from a
picture (Wan 2.2 TI2V 5B), `init_image` (base64 PNG or JPEG, at the request's `width` x `height`) is the
first frame; Wan 2.1 has no use for it. The job runs as the images do, and a 33-frame video takes about 15 minutes (see
[MODELS.md](MODELS.md#video)). A finished job has the video in `result`:

- `b64_json`: the video, base64;
- `mime_type`: the video's type, `video/webm` by default;
- `fps` and `frame_count`.

The video is also saved in `/data/PS5SD/outputs` as `sd_<date>_<time>_<n>.webm`, so it shows in the gallery.

**Template**: `img_gen` and `vid_gen` take `"template"` and `"negative_template"`, strings of at most 8000 bytes
(`400` otherwise): the text the prompt was made from. The saved image keeps them in its parameters; see
[Expand a prompt](#expand-a-prompt).

**Not kept**: `"temporary": true` on `img_gen` or `vid_gen` saves the images or the video as
`tmp_sd_<date>_<time>_<n>.<ext>` instead. They are served like the gallery's files
(`/ps5sd/v1/gallery/<name>`), but the gallery lists them only with `temporary=1`, and PS5SD deletes them when
it starts. `POST /ps5sd/v1/app/gallery/keep` keeps one after all (see [Gallery](#gallery)). The web UI's
**Don't keep on the console** sends it.

```sh
curl http://<console>:7860/sdcpp/v1/vid_gen -d '{"prompt": "a lighthouse on a cliff, waves, evening light", "width": 832, "height": 480, "video_frames": 33, "fps": 16, "sample_params": {"sample_steps": 20, "guidance": {"txt_cfg": 6}}, "output_format": "webm"}'
```

**ControlNet**: with a model whose preset loads a ControlNet (the catalog's SDXL Canny one, or Z-Image
Turbo's Union one, which takes a pose; see [MODELS.md](MODELS.md#controlnet)), `POST /sdcpp/v1/img_gen` takes
a guide image. With a model that has no ControlNet, the guide is ignored.

- `control_image`: the guide, a base64 PNG or a data URL.
- `control_strength`: how closely the result follows the guide (the web UI offers 0.1 to 1.5). Left out, it
  is the server's default, 0.9. The web UI starts at 0.6 for SDXL's Canny ControlNet and at 0.9 for Z-Image's
  Union one, which holds a pose from 0.9 on.
- `image_preprocess`: `"target=control,canny=true"` runs Canny edge detection on the guide first. Leave it out
  when the guide is already an edge map, or a pose or depth image for a ControlNet of that kind.

The body, in `request.json`:

```json
{"prompt": "a stone cottage by a lake in winter", "width": 1024, "height": 1024,
 "control_image": "<base64 PNG>", "control_strength": 0.6,
 "image_preprocess": "target=control,canny=true"}
```

```sh
curl http://<console>:7860/sdcpp/v1/img_gen -H 'Content-Type: application/json' -d @request.json
```

The answer is a job, as for any `img_gen`: poll `GET /sdcpp/v1/jobs/<id>` for the image.

### Text from the text encoder

Since 1.11.0. The text encoders of Z-Image, FLUX.2 Klein 4B, FLUX.3 Klein, Krea 2, Ideogram 4.6 and MOSS-Image are
whole language models (Qwen3 4B, Qwen3-VL 4B, Qwen3-VL 8B, Qwen3.5 9B). `POST /sdcpp/v1/txt_gen` lets the one
that is loaded write text, so it needs no model of its own. A model with an output head of its own (FLUX.2 Klein
9B's Qwen3 8B, Ideogram 4.6's Qwen3-VL 8B, MOSS-Image's Qwen3.5 9B) keeps that head loaded too; the models whose head is tied to the
token embedding need no more weights than an image run. Qwen3.5's tokenizer comes as `tokenizer.json`
(MOSS-Image's `--tokenizer`), which the text encoder already has for its image run. The web UI's **Enhance**
uses it.

```sh
curl http://<console>:7860/sdcpp/v1/txt_gen -H 'Content-Type: application/json' -d '{
  "messages": [
    {"role": "system", "content": "You expand short image prompts. Return only the prompt."},
    {"role": "user", "content": "a cat on a roof"}],
  "max_tokens": 120}'
```

- `messages`: the chat, each `{"role", "content"}` with the role `system`, `user` or `assistant`; at least one
  `user` message, at most 8000 characters together.
- `max_tokens`: 1 to 512 (200). `temperature`: 0 to 2 (0.7); 0 always takes the most likely token. `top_p`:
  above 0, at most 1 (0.8). `seed`: -1 (a new one each run).
- The answer is `202` with a job of the kind `txt_gen`, in the queue of the images: it waits behind a running
  image, and an image waits behind it. `GET /sdcpp/v1/jobs/<id>` gives, when it is `completed`,
  `"result": {"text", "tokens", "prompt_tokens", "ms", "finish_reason"}`; `finish_reason` is `stop` (the model
  ended its answer) or `length` (`max_tokens` reached). While it runs, `progress` counts the tokens. A cancel
  stops it before the next token.
- `400` `invalid_request` for a bad body. `422` `llm_unavailable` when the loaded model cannot write text; the
  message says why (SDXL has CLIP, not a language model; a Qwen3 8B file that leaves its output head out; Anima's
  Qwen3 0.6B Base is a base model, which continues text and answers no chat). `503` `standby` when no model is
  loaded.
- The messages and `max_tokens` together may be at most 2048 tokens. A job with more fails with
  `invalid_request`.
- `GET /sdcpp/v1/capabilities` has `"text_generation": {"available", "llm": {"arch", "name", "size",
  "instruct"}, "reason", "limits", "defaults"}`. `available` says whether the loaded model can write, and
  `reason` why not. `instruct` is `false` for a Base model, which is not `available`.
- A text job saves no file and does not show in the gallery.
- On the console, Qwen3 4B and Qwen3-VL 4B (Q4_K_M) write about 3 tokens a second while the messages and
  `max_tokens` together stay under 256 tokens. The whole chat is computed again for each token, so a long one
  is slower: 1.7 tokens a second at 576 tokens, 0.9 at 1088, 0.5 at 2048
  ([CONSOLE.md](CONSOLE.md#text-from-the-text-encoder-and-enhance-2026-11-30)). So keep `max_tokens` near
  what the answer needs. MOSS-Image's Qwen3.5 9B (Q4_K_M) wrote 32 tokens in 11.3 s at 39 prompt tokens,
  about 3 tokens a second; its output head (Q6_K) stays loaded with the rest of the text encoder.

## Hires fix and upscaling

Upscaler models (ESRGAN and the like: `.pth`, `.pt`, `.safetensors`, `.gguf`) live in
`/data/PS5SD/upscalers`, directly in the folder; the title passes it to sd-server as
`--hires-upscalers-dir`.

| Route | |
|---|---|
| `GET /ps5sd/v1/app/upscalers` | `{"upscalers": [{"name", "file", "bytes"}]}`: the files in that folder |
| `DELETE /ps5sd/v1/app/upscalers/<file>` | delete one; the answer is the list as `GET` gives it |
| `POST /ps5sd/v1/app/downloads` | `{"url": "...", "kind": "upscalers"}` fetches one (a Civitai model of type Upscaler goes there by itself) |
| `PUT /ps5sd/v1/app/uploads/upscalers/<file>` | uploads one |

`GET /sdcpp/v1/capabilities` lists them in `upscalers` (with the built-in `Lanczos`, `Nearest` and the
`Latent` modes); `image_upscale: true` marks the ones `POST /sdcpp/v1/upscale` can use, and `upscale` is
true when there is one.

**Hires fix**: generate, scale up, and sample again at the larger size. On `POST /sdcpp/v1/img_gen`:

```json
"hires": {"enabled": true, "upscaler": "Latent", "scale": 1.5, "steps": 0, "denoising_strength": 0.5}
```

`steps` 0 takes the first pass's steps; the strength trims them (0.5: half of them). `/sdapi/v1/txt2img`
takes A1111's `enable_hr`, `hr_scale`, `hr_upscaler`, `hr_steps`,
`hr_resize_x`/`hr_resize_y` and `denoising_strength`. A batch makes all first passes, then all second
passes: while a job runs, `preview.pass` counts them (images 1 to n, then their hires passes n + 1 to 2n).
The largest size is 4096 on each side. On the console, SDXL Base at 10 steps from 1024x1024 made 1536x1536 in
103 s, 2048x2048 in 202 s, 2560x2560 in 7 minutes and 3072x3072 in 23 minutes; 4096x4096 ran out of memory.
With a guide image (ControlNet) 1536x1536 is the largest that ran (6 minutes); see
[MODELS.md](MODELS.md#controlnet).
`"scale": 1` is a second pass at the same size: it refines the details without making the image larger
(on the console, 832x1216 with iLustMix at 10 steps and a strength of 0.35: 57 s with `Latent` and 63 s
with `Lanczos`, against 30 s without it).

**Upscale an image**: `POST /sdcpp/v1/upscale` with `{"image": "<base64>", "upscaler": "<name>"}` runs the
model over it (4x for most). PS5SD saves the result to the gallery like a generated image and says under
which name in `"saved": ["..."]`; `"return_image": false` leaves the image out of the answer (a 4096 px PNG
is tens of MB). It runs on the GPU between generations, never at the same time. Measured on the console,
1024x1024 to 4096x4096: 62 s with RealESRGAN x4plus, 24 s with RealESRGAN x4plus anime 6B.

```sh
curl -H "Content-Type: application/json" http://<console>:7860/sdcpp/v1/upscale \
     -d '{"image": "'"$(base64 < in.png)"'", "return_image": false}'
```

Send JSON bodies with `Content-Type: application/json`: curl's `-d` otherwise sends a form, which the
server reads only up to 8 KB.

## Image to image and inpainting

`POST /sdcpp/v1/img_gen` takes a start image and a mask (base64 or data URLs):

```json
{"prompt": "...", "init_image": "data:image/png;base64,...", "mask_image": "data:image/png;base64,...",
 "strength": 0.6, "width": 1024, "height": 1024}
```

- `strength` is how much changes: below 1 only that share of the steps runs, so a light change is quick.
- In the mask, white is painted over and black stays; grays blend. Without `mask_image` the whole image
  changes.
- The start image is cropped to the aspect of `width` x `height` and scaled to it. The mask must have the
  start image's size: with another size the run fails ("mask and init source dimensions must match").
- `/sdapi/v1/img2img` takes A1111's `init_images`, `mask`, `denoising_strength` and
  `inpainting_mask_invert` (A1111's hires fix there is for text to image only, and the web UI turns it
  off with a start image).
- An inpainting model (the catalog's SD 1.5 and SDXL inpainting) blends the edges of the mask better;
  any other model inpaints too.

The web UI's **Extend** (outpainting) is this too: it puts the picture on a larger canvas (128 to 512 px
more on each side you choose), fills the new part with the colours of the picture's edge, paints a mask
over the new part and a little way into the picture, and sends that. The server sees an ordinary masked
`img_gen`; a client does the same with its own canvas and mask.

The web UI does more in the page: with "only the masked area" it sends a box around the mask, made at
the model's size, and puts the result back into the start image with a soft edge; a masked result is
always blended over the start image, so the rest of it stays exactly as it was. That finished image goes
to the gallery through:

| Route | |
|---|---|
| `POST /ps5sd/v1/app/gallery` | `{"image": "<base64 PNG or data URL>", "parameters": "<A1111's text>"}`: saved to `/data/PS5SD/outputs` as `sd_<date>_<time>_edit.png`, with the parameters (optional) in the PNG; `201 {"saved": "<name>"}`, `400` for anything that is not a PNG |

## Edit by the prompt

FLUX.2 Klein, FLUX.3 Klein and other edit models change an image by a sentence, without a mask: the image
goes as a reference, and the prompt says what to change ("the same house in winter, snow on the roof"). The
layout and the rest stay.

```json
{"prompt": "the same house at night, light in the windows", "ref_images": ["data:image/png;base64,..."],
 "ref_image_args": "resize_before_vae=false",
 "width": 1024, "height": 1024, "sample_params": {"sample_steps": 4, "guidance": {"txt_cfg": 1}}}
```

- No `init_image` and no `strength`: with them it is image to image again.
- `/sdapi/v1/txt2img` takes the references as `extra_images`.
- `GET /sdcpp/v1/capabilities` says whether the loaded model takes references: `model.ref_image_preset` is
  `"flux2"` for FLUX.2 and FLUX.3 Klein, `"qwen"` for Qwen Image Edit, `"fibo2"` for FIBO 2.0, and so on, and
  `"default"` for a model that takes none. It is `null` without a model. A model with `"default"` ignores
  the reference and makes an image of the prompt alone. The web UI offers the reference for every model
  that has a preset of its own.
- A second reference goes after the first. The prompt can name them "image 1" and "image 2": "the cat from
  image 1 on the sofa of image 2". It puts a thing or a figure into a scene; it does not carry a pose over
  (see [CONSOLE.md](CONSOLE.md)).
- A reference adds as many tokens as its pixels. With `"flux2"`, sd.cpp scales each reference to the area of
  the image made, unless `"ref_image_args": "resize_before_vae=false"` keeps its size. The web UI sends each
  reference at most 768 px a side with that argument; the first is cropped to the aspect of the form, the
  second keeps its own. For other presets it sends the references at the size of the image made.
- Measured on 1.3.1 at 1024x1024 with one reference (2026-11-19): FLUX.2 Klein 4B 52 s with a 1024 px
  reference and 36 s with a 768 px one, Klein 9B at 4 steps 95 and 64 s, FLUX.3 Klein 148 and 102 s.
  Without a reference they take 22, 40 and 56 s. Klein 4B with two 768 px references: 51 s.

## Gallery

Every generated image is also saved as a PNG in `/data/PS5SD/outputs`, and every video in its own format
(see [sd-server's own API](#sd-servers-own-api)). Since 0.9.0 each PNG carries what made it as A1111 does,
in a tEXt chunk named `parameters`, which other tools read too. A request with `"embed_image_metadata":
false` leaves it out of the PNG, the one saved and the one in the answer; since 0.9.13 the console keeps the
text in `outputs/.thumbs/<name>.txt` instead, so the gallery's info, its search and Use all still know it
(the web UI's switch: Create, "Leave the settings out of the file", kept as `image_metadata` in the
[settings](#app-settings)). Since 0.9.5 that includes the loaded preset's name, as `Preset: <name>` in the text
and `"ps5sd": {"preset": "<name>"}` in sd.cpp's JSON. Since 0.9.12 it also says how long the generation
took, from its start to the saved image (with a batch, the whole run): `Time: 52.3 s` and
`"ps5sd": {"seconds": 52.3}`, and a model of several files (FLUX, Z-Image, Wan) fills A1111's empty
`Model:` with its diffusion model's name. A video's parameters and the thumbnails are in
`/data/PS5SD/outputs/.thumbs`. Since 1.1.0 the text and the JSON are the ones stable-diffusion.cpp writes
from what the run used: A1111's sampler names (`Sampler: Euler a, Schedule type: Normal`), and the JSON's
`schema` is `sdcpp.generation/v1` (before, `sdcpp.image.params/v1`).

| Route | |
|---|---|
| `GET /ps5sd/v1/gallery` | the newest first: `name`, `url`, `thumb`, `created`, `size`, `type` (the MIME type: `image/png`, `video/webm`, `image/webp` or `video/x-msvideo`) and `prompt`. `limit` (100, at most 1000) and `offset` page it, `order=oldest` turns it round, `q=<text>` keeps the files whose prompt has that text (any case; not the names and tags below), `type=image` or `type=video` keeps one kind, `temporary=1` lists only the files that are not kept (`tmp_*`, which are left out otherwise). `X-Total-Count` says how many match before `limit` and `offset` |
| `GET /ps5sd/v1/gallery/<name>` | one image as PNG; a video is served with its own type |
| `GET /ps5sd/v1/gallery/thumb/<name>` | the thumbnail, a JPEG at most 320 px a side. Made when the file is saved (a video's from its first frame); a PNG saved before 0.9.0 gets its own on the first request. 404 for a video saved before 0.9.0 |
| `GET /ps5sd/v1/gallery/info/<name>` | what made the file: `{"name", "type", "parameters", "prompt", "sdcpp"}`. `parameters` is A1111's text, `sdcpp` the JSON of the request that sd.cpp puts at its end (prompt, size, seed, sampling, models, LoRAs, hires, video), `null` when there is none |
| `GET /ps5sd/v1/gallery/archive` | every kept file (images and videos, not the `tmp_*` ones) as one ZIP, `ps5sd-gallery-<date>.zip`. See below. `?names=a.png,b.webm` takes only those |
| `POST /ps5sd/v1/gallery/archive` | the same for the files named in the form field `names` (file names, separated by commas, spaces or line breaks; the field may come more than once). `400` without a name, `404` when none of them is in the gallery |
| `DELETE /ps5sd/v1/app/gallery/<name>` | delete one image or video: `{"deleted": "<name>"}`; 400 for a name the gallery does not list (folders, other files), 404 when it is gone already. Its name and tags go with it |
| `GET /ps5sd/v1/app/gallery/labels` | `{"labels": {"<file>": {"title": "Old town at night", "tags": ["night", "houses"], "fav": true}}, "favourites": true}`: the names, tags and favourite marks of the files that have any. `fav` is there only when it is `true`. Since 1.6.0 the answer has `"favourites": true`; an older app's has not, and the web UI then shows no star |
| `POST /ps5sd/v1/app/gallery/labels` | `{"name": "<file>", "title": "...", "tags": ["..."], "fav": true}`: sets a file's name (one line, at most 100 characters) and tags (at most 20, each at most 40 characters, no commas; one that is there twice in any case counts once), or its favourite mark. An empty title without tags removes them, unless the file is a favourite. A body with only `name` and `fav` changes the mark and leaves the name and tags; a body with `title` or `tags` and no `fav` leaves the mark. `200 {"name", "title", "tags", "fav"}` as kept; `404` for a file that is not there |
| `POST /ps5sd/v1/app/gallery/keep` | `{"name": "tmp_<file>"}`: keeps a file that was made with `"temporary": true`; it becomes `<file>`, with its thumbnail and parameters. `200 {"kept": "<file>"}`, `404` when there is no such file, `409` when `<file>` is taken |
| `POST /ps5sd/v1/app/gallery/copy` | `{"to": "usb0", "names": ["<file>", ...]}`: copies files to a USB drive (see below); without `names`, or with an empty list, the whole gallery. `202` with the state as `GET` gives it, `409` while a copy runs, `400` for a drive that is not `usb0` to `usb7` or has nothing mounted, and for a name the gallery does not list |
| `GET /ps5sd/v1/app/gallery/copy` | the last copy: `{"state": "idle", "to": "usb0", "done": 0, "total": 0, "skipped": 0, "bytes": 0, "error": ""}`; `state` is `idle`, `copying`, `done` or `failed`. `done` counts the files copied and skipped |

The archive is made while it is sent, so the console holds one piece of a file in memory, whatever the size
of the gallery, and the answer has no `Content-Length`. The files are stored, not compressed (a PNG and a WebM
are compressed already). A file's parameters, when they are in `.thumbs/<name>.txt` (a video's, or a PNG saved
without them), come as `<name>.txt` next to it. A file that is gone by the time it is read is left out. A
file of 4 GiB or more, or 65535 files or more, make a ZIP64 archive, which every current unzip tool reads.
The web UI's Download all is a link to the `GET` route, and its Download on a selection of files is a form that
`POST`s the names. With an API key, both work with the login cookie as well (the form needs no
`X-PS5SD-Request` header, which a form cannot add); a script sends the key as for any route.

The names, tags and favourite marks are kept in `/data/PS5SD/outputs/.labels.json`, not in the files, so a PNG
stays as it was made. The web UI's search finds names and tags; the gallery's `q` does not. The web UI's
star (in the viewer and on the tiles) sets `fav`, and its filter **Favourites** shows the files that have it.

### Copies on a USB drive

A recovery of the console can wipe `/data`, and the gallery with it. A copy goes to the folder `PS5SD` on a
USB drive (`/mnt/usb0/PS5SD/` for `usb0`), under the same names. A file's parameters, when the gallery keeps
them in `.thumbs/<name>.txt`, go to `PS5SD/.thumbs/` on the drive. A file that is there already with the
same size is skipped, so a second copy of the whole gallery only adds what is new. Files made with
`"temporary"` are not copied. The drive must be formatted exFAT or FAT32. The copy runs on its own thread and
writes through ftpsrv, as the downloader does. 43 files (79 MB) took about 6 s to a USB stick.

The setting `usb_copy` (see [App settings](#app-settings)) copies each new image or video to a drive as it is
saved. [Storage](#storage) lists the drives that are plugged in.

### The gallery on the TV

With a DualSense, the TV shows the gallery as a slideshow. **Triangle** on the dashboard opens it. The dashboard
says so in the tile of the recent images, or says why it cannot: no controller was found, or the images are
hidden on the TV (`tv_images`, see [App settings](#app-settings)). Then:

| Button | |
|---|---|
| Right (D-pad or left stick) | the next picture, an older one; held, it repeats |
| Left (D-pad or left stick) | a newer picture; after the newest it goes round to the oldest |
| Options | starts and stops the automatic advance (5 seconds a picture); a line along the bottom shows the time left |
| Circle | back to the dashboard |

The slideshow starts on the newest picture. The pictures are the gallery's PNG files, newest first, as the
web UI lists them. Videos are left out (the TV shows no video, and a video's thumbnail is too small for the
screen), and so are images made with `"temporary"`. The folder is read again every few seconds and when a job
ends, so new pictures join: if the newest picture is on the screen, the new one takes its place. While a job
runs, its progress shows in the top right corner. The hints at the bottom fade four seconds after the last
press. A picture larger than 4096 x 4096 pixels, or one that cannot be read, shows as a note; the automatic
advance moves on after its time as for any picture.

Turning `tv_images` off while the slideshow is open closes it. The slideshow keeps the picture on the screen
and its two neighbours in memory, decoded to at most 1920 pixels, and lets go of them when it closes.

## App settings

Kept in `/data/PS5SD/settings.json` on the console, so they hold for every browser and survive a
restart.

| Route | |
|---|---|
| `GET /ps5sd/v1/app/settings` | `{"tv_images": true, "tv_api_key": true, "fan": "quiet", "fan_target": 85, "image_metadata": true, "usb_copy": "", "default_presets": {}}` |
| `POST /ps5sd/v1/app/settings` | change what the body sets, like `{"tv_images": false}`; the answer is the settings as `GET` gives them, 400 for a field of the wrong type |

`tv_images` false: the dashboard on the TV shows no images (no live preview, no last image, no
thumbnails, no slideshow) and no prompts. The web UI's switch is in Settings, "Show images and prompts on the TV".

`tv_api_key` false: the TV does not show the API key. The switch is in Settings, under API key.

`image_metadata` false: the web UI sends `"embed_image_metadata": false` with each image, so the PNG
carries no prompt and no settings (see [Gallery](#gallery)). Only the web UI reads it; an API client sends
the field itself.

`usb_copy`: `""` (off) or a drive, `usb0` to `usb7`. Each image or video the server saves is copied to the
folder `PS5SD` on that drive, in the background (see [Copies on a USB drive](#copies-on-a-usb-drive)). When
the drive is not plugged in, the file is skipped and the log says so. The web UI's switch is in Settings,
under Storage.

`default_presets`: `{"<model_file>": "<preset id>"}`, the preset the web UI loads when you press **Use** on a
model (Models, the ☆ of a preset). A `POST` merges it: `{"default_presets": {"model.gguf": "fast"}}` sets
one, `""` or `null` drops one, the others stay. Only the web UI reads it: an API that switches models
(`sd_model_checkpoint`, `/ps5sd/v1/app/models/active`) loads the id it names.

`fan`: `quiet`, `balanced`, `cool` or `manual`; `fan_target`: manual's target temperature, 70 to 95 °C.
The PS5 speeds its fan up when the chip nears a target temperature (91 °C on the console we measured);
the modes lower that target and leave the speed to the console's own fan control. Quiet leaves it,
Balanced is 3 °C under it, Cool 6 °C, Manual `fan_target`, but never over the console's own target and
never under 70 °C. A payload sets it, as a title may not: `payloads/ps5sd-fan.elf`, sent to the ELF loader
on port 9021 and told the mode every 3 s on `127.0.0.1:9075`. It lowers the target one degree every 20 s
and raises it at once. In Quiet, or 15 s after PS5SD stopped telling it the mode (PS5SD closed), it puts
the console's own target back and ends. A console target under 70 °C (another payload can leave one, and the
fan then runs loud) counts as 91 °C: `stock` is 91 and Quiet writes 91 back. The web UI's buttons are in
Settings, under Fan.
