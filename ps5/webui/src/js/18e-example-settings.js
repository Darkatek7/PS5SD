  // ---------- an example picture's settings in the Create tab ----------
  // Civitai keeps what a picture was made with (its "meta"); the lookup keeps the part the form can use
  // (API.md: ImageMeta). A model's example loads that model first when another one is loaded, as Use all
  // does. A LoRA's example keeps the model in use, and the LoRA goes into the form.

  // AUTOMATIC1111's sampler names (lower case, without a schedule type) as stable-diffusion.cpp's.
  var A1111_SAMPLERS = {
    'euler a': 'euler_a', 'euler ancestral': 'euler_a', 'euler': 'euler', 'heun': 'heun', 'dpm2': 'dpm2',
    'dpm++ 2s a': 'dpm++2s_a', 'dpm++ 2m': 'dpm++2m', 'dpm++ 2m v2': 'dpm++2mv2', 'dpm++ 2m sde': 'dpm++2m_sde',
    'dpm++ 2m sde gpu': 'dpm++2m_sde_bt', 'lcm': 'lcm', 'ddim': 'ddim_trailing', 'tcd': 'tcd', 'ipndm': 'ipndm',
    'ipndm_v': 'ipndm_v', 'lms': 'lms', 'res multistep': 'res_multistep', 'res 2s': 'res_2s', 'er sde': 'er_sde',
    'euler cfg++': 'euler_cfg_pp', 'euler a cfg++': 'euler_a_cfg_pp'
  };
  // Its schedule types; '' is the sampler's own default.
  var A1111_SCHEDULERS = {
    'karras': 'karras', 'exponential': 'exponential', 'sgm uniform': 'sgm_uniform', 'simple': 'simple', 'beta': 'beta',
    'align your steps': 'ays', 'kl optimal': 'kl_optimal', 'normal': '', 'automatic': '', 'uniform': '', 'ddim': ''
  };

  function hasOption(id, value) {
    var sel = $(id);
    for (var i = 0; sel && i < sel.options.length; i++) if (sel.options[i].value === value) return true;
    return false;
  }

  // "DPM++ 2M Karras" and "Karras" as {sampler, scheduler}; miss: the names that have no match here.
  function mapSampler(sampler, schedule) {
    var out = { sampler: '', scheduler: '', miss: [] };
    var s = trim(String(sampler || '')).toLowerCase().replace(/\s+/g, ' ');
    var sch = trim(String(schedule || '')).toLowerCase().replace(/\s+/g, ' ');
    // the older names carry the schedule type at the end: "DPM++ 2M Karras"
    for (var k in A1111_SCHEDULERS) {
      if (A1111_SCHEDULERS.hasOwnProperty(k) && k !== 'ddim' && s.length > k.length + 1 && s.slice(-k.length - 1) === ' ' + k) {
        if (!sch) sch = k;
        s = s.slice(0, -k.length - 1);
        break;
      }
    }
    if (s) {
      var m = A1111_SAMPLERS.hasOwnProperty(s) ? A1111_SAMPLERS[s] : s.replace(/ /g, '_');
      if (hasOption('sampler', m)) out.sampler = m; else out.miss.push('sampler ' + sampler);
    }
    if (sch) {
      var c = A1111_SCHEDULERS.hasOwnProperty(sch) ? A1111_SCHEDULERS[sch] : sch.replace(/ /g, '_');
      if (c && hasOption('scheduler', c)) out.scheduler = c;
      else if (c) out.miss.push('schedule ' + schedule);
    }
    return out;
  }

  // A name as the matching compares it: lower case, letters and digits only.
  function looseName(s) { return String(s || '').toLowerCase().replace(/\.(gguf|safetensors|ckpt|sft|pt|bin)$/, '').replace(/[^a-z0-9]/g, ''); }

  // The installed LoRA a name of Civitai means (a <lora:NAME:w> or a resource), or null: the same name, else
  // the longest installed name (6 letters or more) that it starts with, as pixel-art-xl-v1.1 for pixel-art-xl.
  function loraByName(name) {
    var want = looseName(name), list = loraList || [], best = null, bestLen = 0;
    if (!want) return null;
    for (var i = 0; i < list.length; i++) {
      var a = looseName(baseName(list[i].path)), b = looseName(list[i].name);
      if (a === want || b === want) return list[i];
      var n = Math.max(a.length >= 6 && want.indexOf(a) === 0 ? a.length : 0, b.length >= 6 && want.indexOf(b) === 0 ? b.length : 0);
      if (n > bestLen) { best = list[i]; bestLen = n; }
    }
    return best;
  }

  // Does a name of Civitai mean this LoRA? self: its names (loose); the same name, or one that starts with one.
  function isSelf(name, self) {
    var n = looseName(name);
    for (var k in self) if (self.hasOwnProperty(k) && (n === k || (k.length >= 6 && n.indexOf(k) === 0))) return true;
    return false;
  }

  // The form's values of a picture: the prompt without <lora:...>, the LoRAs that are installed, and what
  // did not fit. lora: the LoRA whose example it is (it goes in), or null; self: the names it has on Civitai.
  function exampleSettings(meta, lora, self) {
    var x = { prompt: '', negative: String(meta.negative || ''), loras: [], missing: [], miss: [] };
    var seen = {}, mine = {};
    for (var s = 0; self && s < self.length; s++) if (looseName(self[s])) mine[looseName(self[s])] = true;
    function addLora(l, w) {
      if (seen[l.path]) return;
      seen[l.path] = true;
      x.loras.push({ path: l.path, m: w });
    }
    function want(name, w) {
      var l = lora && isSelf(name, mine) ? lora : loraByName(name);
      var weight = Number(w);
      if (isNaN(weight) || !isFinite(weight)) weight = 0;
      if (l) addLora(l, weight || loraWeight(l.path) || 1);
      else if (x.missing.indexOf(name) < 0) x.missing.push(name);
    }
    x.prompt = String(meta.prompt || '').replace(/<lora:([^:>]+)(?::([^>]*))?>/gi, function (all, name, w) {
      want(name, parseFloat(w));
      return '';
    }).replace(/[ \t]*,[ \t]*,/g, ',').replace(/[ \t]{2,}/g, ' ').replace(/^[\s,]+|[\s,]+$/g, '');
    // a resource of the same file as a <lora:> of the prompt adds nothing (want keeps the first)
    var res = meta.loras || [];
    for (var i = 0; i < res.length; i++) if (res[i] && res[i].name) want(res[i].name, res[i].weight);
    if (lora) addLora(lora, loraWeight(lora.path) || 1);
    var sm = mapSampler(meta.sampler, meta.scheduler);
    x.sampler = sm.sampler;
    x.scheduler = sm.scheduler;
    x.miss = sm.miss;
    return x;
  }

  // Into the form. name: what the toast calls the picture.
  function applyExample(meta, x, name) {
    $('prompt').value = x.prompt;
    $('neg').value = x.negative;
    negShow(!!x.negative);
    var cfg = Number(meta.cfg);
    setForm({
      w: meta.width, h: meta.height, steps: meta.steps, cfg: cfg > 0 ? cfg : null,
      sampler: x.sampler || 'default', scheduler: x.scheduler || 'default', clip: meta.clip_skip,
      seed: meta.seed !== undefined && meta.seed !== null ? meta.seed : -1, loras: x.loras, hr: null
    });
    if (!st.video && st.mode !== 'guide') setMode('image');
    persist();
    var randOff = randomBooks() !== null;
    if (randOff) bkRandSet(false);
    var notes = [];
    if (x.missing.length) notes.push('Not installed: ' + x.missing.join(', ') + '.');
    if (x.miss.length) notes.push('Not here, so the default stays: ' + x.miss.join(', ') + '.');
    toast('The prompt and the settings of ' + name + ' are in the form.' + (randOff ? ' Random prompt is off now.' : '') +
      (notes.length ? ' ' + notes.join(' ') : ''), notes.length ? 9000 : 4000);
  }

  // Use its settings. f: the open Info dialog ({l, model}); n: the picture's number in data.images.
  function useExample(f, n) {
    var im = f && f.data && f.data.images ? f.data.images[n] : null;
    var meta = im && im.meta;
    if (!meta) return;
    var name = 'picture ' + (n + 1) + ' of ' + f.title;
    var c = f.data.civitai || {};
    var x = exampleSettings(meta, f.model ? null : f.l, f.model ? null : [c.model, f.l.name, baseName(f.l.path)]);
    closeLoraInfo();
    setView('create');
    // a model's: loaded unless one of its presets is (the same file)
    var m = f.model ? f.l : null;
    var loaded = st.mdl && st.mdl.loaded && !st.mdl.standby ? findModel(st.mdl.loaded) : null;
    // one that cannot load (a part of a model, a format the PS5 cannot run): the settings alone
    var loads = m && !m.part && !(m.format && !m.format.loads) && !(m.missing && m.missing.length);
    if (m && loads && !(loaded && loaded.model_path === m.model_path) && !st.sw) {
      st.pendingInfo = { id: m.id, name: name, example: { meta: meta, x: x } };
      toast('Loading ' + titleOf(m) + '. The prompt and the settings of ' + name + ' follow when it is ready.', 6000);
      useModel(m);
      return;
    }
    applyExample(meta, x, name);
  }
