  // ---------- what the console knows about a LoRA or a model: trigger words, strength, notes, pictures ----------
  // From the sidecar next to the file (AUTOMATIC1111's <name>.json). GET loras says per file whether there
  // is one (info, trigger, weight, base, preview, lookup); loras/info/<path> has the rest; loras/lookup/<path>
  // asks Civitai or Hugging Face and fills it. A model's main file has the same under models/ (since 1.8.6;
  // GET models gives its model_path). The pictures of Civitai are blurred as in the search. A picture of
  // the lookup can be picked: its settings into the form, the preview, a copy on this device.
  var loraStamp = {};   // path: a number that changes with the picture (the address of the <img> changes)
  var modelStamp = {};  // a model's model_path: the same
  var loraBusy = {};    // path (a model's: 'model:' + model_path): a lookup of it is under way
  var liFor = null;     // the open Info dialog: {l, model, title, ticket, data, pick}
  var look = null;      // Look up all: {list, i, stop, found, none, fail}

  // The console has the 1.8 LoRA routes (until a route says no): the Info and Look up items show.
  function loraTools() { return tokState !== false; }

  function loraEntry(path) {
    var list = loraList || [];
    for (var i = 0; i < list.length; i++) if (list[i].path === path) return list[i];
    return null;
  }

  function loraWeight(path) {
    var e = loraEntry(path), w = e ? Number(e.weight) : 0;
    return w && !isNaN(w) ? w : 0;
  }

  function loraTrigger(path) {
    var e = loraEntry(path);
    return e && typeof e.trigger === 'string' ? e.trigger : '';
  }

  function loraPreviewUrl(path) {
    return APP + '/loras/preview/' + encodePath(path) + (loraStamp[path] ? '?t=' + loraStamp[path] : '');
  }

  function modelPreviewUrl(m) {
    return APP + '/models/preview/' + encodePath(m.model_path) + (modelStamp[m.model_path] ? '?t=' + modelStamp[m.model_path] : '');
  }

  // The console has the model routes: its GET models gives model_path (1.8.6 on).
  function modelTools(m) { return !!(m && m.model_path) && loraTools(); }

  // A route of the open dialog's file: loras/<what>/<path> or models/<what>/<model_path>.
  function infoUrl(f, what) {
    return APP + (f.model ? '/models/' : '/loras/') + what + '/' + encodePath(f.model ? f.l.model_path : f.l.path);
  }

  // The entries of the library with this model file take what the console answered (presets share it).
  function mergeModelInfo(m, d) {
    var list = st.mdl && st.mdl.models ? st.mdl.models : [m];
    if (list.indexOf(m) < 0) list = list.concat([m]);
    for (var i = 0; i < list.length; i++) {
      var e = list[i];
      if (e.model_path !== m.model_path) continue;
      e.info = true;
      if (d.preview) e.preview = true; else delete e.preview;
      if (d.preview_nsfw_level !== undefined) e.preview_nsfw_level = d.preview_nsfw_level; else delete e.preview_nsfw_level;
      if (d.lookup) e.lookup = d.lookup; else delete e.lookup;
    }
    modelStamp[m.model_path] = new Date().getTime();
  }

  // The list's entry takes what the console answered (the info of one LoRA).
  function mergeLoraInfo(l, d) {
    l.info = true;
    var keys = ['trigger', 'weight', 'base', 'preview', 'lookup'];
    for (var i = 0; i < keys.length; i++) {
      if (d[keys[i]]) l[keys[i]] = d[keys[i]]; else delete l[keys[i]];
    }
    if (d.preview_nsfw_level !== undefined) l.preview_nsfw_level = d.preview_nsfw_level;
    // the list and the mode (the console of 1.8.2 and later); without them the one string stays
    if (d.triggers && d.triggers.length !== undefined) {
      l.triggers = d.triggers;
      l.trigger_mode = d.trigger_mode;
      l.trigger_count = d.trigger_count;
      delete l.oldApp;
    } else {
      delete l.triggers;
      delete l.trigger_mode;
      delete l.trigger_count;
      if (l.trigger) l.oldApp = true; else delete l.oldApp;
    }
    loraStamp[l.path] = new Date().getTime();
  }

  function errCodeAny(data) {
    return errCode(data) || (data && typeof data.code === 'string' ? data.code : '');
  }

  // A picture that is blurred until it is clicked when its level is R or above (4): img is the <img>
  // and wrap its box. level: Civitai's nsfw level.
  function blurPicture(wrap, level) {
    if ((Number(level) || 0) < CV_MATURE) return;
    wrap.className += ' nsfw';
    wrap.setAttribute('role', 'button');
    wrap.tabIndex = 0;
    wrap.setAttribute('aria-label', 'Mature picture: show it');
    wrap.appendChild(el('span', 'cvmask', 'Mature. Click to show'));
    var reveal = function (e) {
      if (wrap.className.indexOf(' shown') >= 0) return true;
      wrap.className += ' shown';
      wrap.removeAttribute('role');
      if (e && e.stopPropagation) e.stopPropagation();
      return false;
    };
    wrap.onclick = reveal;
    wrap.onkeydown = function (e) { e = e || window.event; if (e.keyCode === 13 || e.keyCode === 32) return reveal(e); return true; };
  }

  // ---- the trigger words in the Info dialog: chips (a press turns one on or off, × removes it), a field to
  // add, the mode. liFor.trig is {items, mode, count, srv}; srv: the console keeps the list and the mode.
  function liSetTrig(e) {
    if (!liFor) return;
    liFor.trig = { items: loraItems(e), mode: loraModeOf(e), count: loraCountOf(e),
      srv: !!(e && e.triggers && e.triggers.length !== undefined) };
    $('li-trigger').value = '';
    liDrawTrig();
  }

  function liDrawTrig() {
    var t = liFor && liFor.trig, box = $('li-chips'), mode = $('li-mode');
    clear(box);
    clear(mode);
    if (!t) return;
    for (var i = 0; i < t.items.length; i++) {
      (function (idx) {
        box.appendChild(trigChip(t.items[idx], function () {
          t.items[idx].on = !t.items[idx].on;
          liDrawTrig();
        }, function () {
          t.items.splice(idx, 1);
          liDrawTrig();
          $('li-trigger').focus();
        }));
      })(i);
    }
    if (!t.items.length) box.appendChild(el('span', 'mmeta', 'No trigger words yet.'));
    if (t.srv) {
      mode.appendChild(trigModeControls(t.mode, t.count, function (m, n) { t.mode = m; t.count = n; }));
      mode.appendChild(el('div', 'mmeta', t.mode === 'all' ? '__lora__ puts in the words that are on.'
        : t.mode === 'one' ? '__lora__ puts in one of the words that are on, a new one for each image.'
        : '__lora__ puts in ' + t.count + ' of the words that are on, new ones for each image.'));
    }
  }

  // Take what is typed in the field as items: a comma or Enter ends one. all: also the rest, without a comma.
  function liAddTrig(all) {
    var t = liFor && liFor.trig, f = $('li-trigger');
    if (!t) return;
    var parts = f.value.split(','), rest = all ? '' : parts.pop();
    for (var i = 0; i < parts.length; i++) {
      var w = trim(parts[i]).replace(/\s+/g, ' ');
      if (!w || t.items.length >= 100) continue;
      var dup = false;
      for (var j = 0; j < t.items.length; j++) if (t.items[j].text.toLowerCase() === w.toLowerCase()) dup = true;
      if (!dup) t.items.push({ text: w.slice(0, 200), on: true });
    }
    f.value = rest;
    liDrawTrig();
  }

  // ---- the Info dialog
  function openLoraInfo(l) { openInfo(l, false, readable(l.name || loraName(l.path))); }

  // m: an entry of GET models with a model_path (the default preset of a model with several).
  function openModelInfo(m, title) { openInfo(m, true, title || titleOf(m)); }

  function openInfo(l, model, title) {
    liFor = { l: l, model: model, title: title, ticket: (liFor ? liFor.ticket : 0) + 1, data: null, pick: null };
    var my = liFor.ticket, f = liFor;
    text($('li-title'), title);
    // a model's bytes count all its files (text encoder, VAE), not only the main file named here
    var nfiles = model && l.files ? l.files.length : 1;
    text($('li-file'), (model ? l.model_path : l.path) +
      (l.bytes > 0 ? ' · ' + bytes(l.bytes) + (nfiles > 1 ? ' (all ' + nfiles + ' files)' : '') : ''));
    show('li-trig-box', !model);
    show('li-weight-box', !model);
    if (!model) liSetTrig(l);
    $('li-weight').value = !model && l.weight ? l.weight : '';
    $('li-notes').value = '';
    clear($('li-imgs'));
    clear($('li-facts'));
    liDrawPick();
    show('li-desc-box', false);
    text($('li-err'), '');
    $('li-save').disabled = true;
    var busy = !!loraBusy[busyKey(f)];
    $('li-look').disabled = busy;
    text($('li-look'), busy ? 'Looking up…' : 'Look up online');
    show('lidlg', true, 'flex');
    (model ? $('li-notes') : $('li-trigger')).focus();
    req('GET', infoUrl(f, 'info'), null, function (code, data) {
      if (!liFor || liFor.ticket !== my) return;
      if (code === 200 && data) {
        drawInfo(f, data);
        $('li-save').disabled = false;
      } else if (code === 404) {
        closeLoraInfo();
        toast(title + ' is not on the console any more.', 5000);
        if (model) loadModels(null); else loadLoras(null);
      } else {
        text($('li-err'), errText(code, data, 'Could not read the info'));
        $('li-save').disabled = false;
      }
    }, 15000);
  }

  function liFact(box, label, value, url) {
    var row = el('div', 'mmeta');
    row.appendChild(document.createTextNode(label + ': '));
    if (url && /^https:\/\//i.test(url)) {
      var a = el('a', '', value);
      a.href = url;
      a.target = '_blank';
      a.rel = 'noopener';
      row.appendChild(a);
    } else {
      row.appendChild(document.createTextNode(value));
    }
    box.appendChild(row);
  }

  function busyKey(f) { return f.model ? 'model:' + f.l.model_path : f.l.path; }

  // What the dialog shows of an answer: the fields to edit, then the facts, the description, the pictures.
  function drawInfo(f, d) {
    var l = f.l;
    f.data = d;
    if (!f.model) {
      liSetTrig(d);
      $('li-weight').value = d.weight ? d.weight : '';
    }
    $('li-notes').value = d.notes || '';
    var box = $('li-facts');
    clear(box);
    var c = d.civitai || {}, h = d.hf || {};
    if (d.base) liFact(box, 'Base model', d.base);
    if (f.model && d.trigger) liFact(box, 'Words Civitai lists', d.trigger);
    if (c.url) liFact(box, 'Civitai', (c.model || 'model page') + (c.version ? ', ' + c.version : ''), c.url);
    if (h.url) liFact(box, 'Hugging Face', h.repo || h.url, h.url);
    if (d.source && d.source !== c.url && d.source !== h.url) liFact(box, 'Downloaded from', d.source, d.source);
    if (d.lookup === 'not_found') liFact(box, 'Online', 'Civitai does not know this file');
    else if (d.looked_up) liFact(box, 'Looked up', String(d.looked_up).replace('T', ' ').replace(/:\d\dZ$/, ' UTC').replace(/Z$/, ' UTC'));
    if (!box.firstChild) box.appendChild(el('div', 'mmeta', 'Nothing is known about this file yet. Look up online asks Civitai and Hugging Face.'));
    text($('li-desc'), d.description || '');
    show('li-desc-box', !!d.description);
    var imgs = $('li-imgs');
    clear(imgs);
    f.pick = null;
    f.tiles = [];
    // n: the picture's number in d.images; -1 for the console's preview
    function add(src, level, n, label) {
      var w = el('div', 'liimg pick');
      var im = document.createElement('img');
      im.alt = '';
      im.src = src;
      im.setAttribute('loading', 'lazy');
      im.setAttribute('referrerpolicy', 'no-referrer');
      w.appendChild(im);
      blurPicture(w, level);
      // a mature one shows at the first press and is picked at the next
      var reveal = w.onclick, revealKey = w.onkeydown;
      w.onclick = function (e) {
        if (reveal && reveal(e) === false) { w.setAttribute('role', 'button'); return false; }
        liPick(f, n, w);
        return false;
      };
      w.onkeydown = function (e) {
        e = e || window.event;
        if (e.keyCode !== 13 && e.keyCode !== 32) return true;
        if (revealKey && w.className.indexOf(' shown') < 0 && w.className.indexOf(' nsfw') >= 0) {
          revealKey(e);
          w.setAttribute('role', 'button');
          return false;
        }
        liPick(f, n, w);
        if (e.preventDefault) e.preventDefault();
        return false;
      };
      w.setAttribute('role', 'button');
      w.tabIndex = 0;
      if (level < CV_MATURE || !level) w.setAttribute('aria-label', label);
      imgs.appendChild(w);
      f.tiles.push(w);
    }
    if (d.preview) add(f.model ? modelPreviewUrl(l) : loraPreviewUrl(l.path), d.preview_nsfw_level, -1, 'The preview');
    var im = d.images || [];
    for (var i = 0; i < im.length && i < 6; i++) {
      var u = liImgUrl(im[i].url);
      if (u) add(u, im[i].nsfw_level, i, 'Picture ' + (i + 1));
    }
    liDrawPick();
  }

  // A picture of the info: an https address (Civitai, Hugging Face), or one of the console's own previews.
  function liImgUrl(u) {
    return /^\/ps5sd\/v1\/app\/(loras|models)\/preview\//.test(u) ? u : civImg(u);
  }

  // ---- a picked picture: what it was made with, and what can be done with it
  function liPick(f, n, tile) {
    if (liFor !== f) return;
    f.pick = f.pick === n ? null : n;
    for (var i = 0; i < f.tiles.length; i++) {
      f.tiles[i].className = f.tiles[i].className.replace(/ picked/g, '') + (f.tiles[i] === tile && f.pick !== null ? ' picked' : '');
    }
    liDrawPick();
  }

  // "Steps 25 · CFG 6.5 · DPM++ 2M Karras · Seed 42 · 832×1216", the prompt, the LoRAs.
  function metaText(m) {
    var bits = [];
    if (m.steps) bits.push('Steps ' + m.steps);
    if (m.cfg) bits.push('CFG ' + m.cfg);
    if (m.sampler) bits.push(m.sampler + (m.scheduler && String(m.sampler).toLowerCase().indexOf(String(m.scheduler).toLowerCase()) < 0 ? ', ' + m.scheduler : ''));
    else if (m.scheduler) bits.push(m.scheduler);
    if (m.seed !== undefined) bits.push('Seed ' + m.seed);
    if (m.width && m.height) bits.push(m.width + '×' + m.height);
    if (m.clip_skip) bits.push('CLIP skip ' + m.clip_skip);
    var out = bits.join(' · ');
    var ls = [];
    for (var i = 0; m.loras && i < m.loras.length; i++) ls.push(m.loras[i].name + (m.loras[i].weight ? ' ' + m.loras[i].weight : ''));
    if (ls.length) out += (out ? '\n' : '') + 'LoRAs: ' + ls.join(', ');
    if (m.prompt) out += (out ? '\n' : '') + 'Prompt: ' + (m.prompt.length > 400 ? m.prompt.slice(0, 400) + '…' : m.prompt);
    if (m.negative) out += '\nNegative: ' + (m.negative.length > 200 ? m.negative.slice(0, 200) + '…' : m.negative);
    return out;
  }

  function liDrawPick() {
    var f = liFor, d = f && f.data, has = !!(d && ((d.images && d.images.length) || d.preview));
    show('li-pick', has);
    if (!has) return;
    var n = f.pick, im = n !== null && n >= 0 && d.images ? d.images[n] : null;
    show('li-pick-btns', n !== null, 'flex');
    if (n === null) {
      text($('li-pick-text'), 'Press a picture: what it was made with, Use its settings, Make it the preview, Save the picture.');
      return;
    }
    var meta = im && im.meta;
    text($('li-pick-text'), n < 0 ? 'The preview on the console.'
      : meta ? 'Picture ' + (n + 1) + ': ' + metaText(meta)
        : 'Picture ' + (n + 1) + '. Its settings are not known: Civitai does not say, or the info is older. Look up online asks again.');
    show('li-use', !!meta, 'inline-block');
    show('li-setprev', n >= 0, 'inline-block');
  }

  // A copy of the picked picture on this device: the whole picture when Civitai has one.
  function liSave() {
    var f = liFor, d = f && f.data, n = f ? f.pick : null;
    if (!d || n === null) return;
    var im = n >= 0 && d.images ? d.images[n] : null;
    var whole = im ? String(im.full || im.url || '') : '';
    var url = n < 0 ? (f.model ? modelPreviewUrl(f.l) : loraPreviewUrl(f.l.path)) : /^https:\/\//i.test(whole) ? whole : liImgUrl(whole);
    if (!url) return;
    var stem = String(f.title || 'picture').replace(/[^A-Za-z0-9._-]+/g, '-').replace(/^-+|-+$/g, '') || 'picture';
    var name = stem + (n < 0 ? '-preview' : '-' + (n + 1));
    var x = new XMLHttpRequest();
    x.open('GET', url, true);
    x.responseType = 'blob';
    x.onload = function () {
      if (x.status !== 200 || !x.response) { window.open(url, '_blank', 'noopener'); return; }
      var type = x.response.type || '', ext = /png/.test(type) ? '.png' : /webp/.test(type) ? '.webp' : /gif/.test(type) ? '.gif' : '.jpeg';
      var href = URL.createObjectURL(x.response), a = document.createElement('a');
      a.href = href;
      a.download = name + ext;
      document.body.appendChild(a);
      a.click();
      document.body.removeChild(a);
      setTimeout(function () { URL.revokeObjectURL(href); }, 10000);
    };
    // a server that does not let this page read the picture: it opens in a tab to save from there
    x.onerror = function () { window.open(url, '_blank', 'noopener'); };
    x.send();
  }

  // Make it the preview: the console fetches the picture and keeps it next to the file.
  function liSetPreview() {
    var f = liFor, n = f ? f.pick : null;
    if (!f || n === null || n < 0) return;
    $('li-setprev').disabled = true;
    text($('li-err'), '');
    req('POST', infoUrl(f, 'preview'), { image: n }, function (code, data) {
      $('li-setprev').disabled = false;
      if (code === 200 && data) {
        if (f.model) { mergeModelInfo(f.l, data); drawModels(); }
        else { mergeLoraInfo(f.l, data); drawLoraList(); drawLoraPicker(); }
        if (liFor === f) drawInfo(f, data);
        toast('Picture ' + (n + 1) + ' is the preview of ' + f.title + ' now.');
        return;
      }
      var msg = code === 502 ? 'The console could not fetch the picture. Try again later.' : errText(code, data, 'Could not set the preview');
      if (liFor === f) text($('li-err'), msg); else toast(msg, 6000);
    }, 60000);
  }

  function closeLoraInfo() {
    show('lidlg', false);
    liFor = null;
  }

  function saveLoraInfo() {
    var f = liFor;
    if (!f) return;
    if (f.model) { saveModelInfo(f); return; }
    var w = trim($('li-weight').value), wn = w === '' ? 0 : Number(w);
    if (isNaN(wn) || wn < -100 || wn > 100) { text($('li-err'), 'The strength is a number from -100 to 100, or empty.'); return; }
    text($('li-err'), '');
    $('li-save').disabled = true;
    liAddTrig(true);
    var t = f.trig, body = { weight: wn, notes: $('li-notes').value };
    if (t && t.srv) {
      body.triggers = t.items;
      body.trigger_mode = t.mode;
      body.trigger_count = t.count;
    } else {
      // an older app: one string, the words that are on
      var on = [];
      for (var k = 0; t && k < t.items.length; k++) if (t.items[k].on) on.push(t.items[k].text);
      body.trigger = on.join(', ');
    }
    req('POST', APP + '/loras/info/' + encodePath(f.l.path), body, function (code, data) {
      if (!liFor || liFor !== f) return;
      $('li-save').disabled = false;
      if (code !== 200 || !data) {
        if (code === 404) { closeLoraInfo(); toast(f.l.name + ' is not on the console any more.', 5000); loadLoras(null); return; }
        text($('li-err'), errText(code, data, 'Could not save'));
        return;
      }
      mergeLoraInfo(f.l, data);
      closeLoraInfo();
      drawLoraList();
      drawLoraPicker();
      toast('Saved the info of ' + (f.l.name || loraName(f.l.path)) + '.');
    }, 15000);
  }

  // A model's notes.
  function saveModelInfo(f) {
    text($('li-err'), '');
    $('li-save').disabled = true;
    req('POST', infoUrl(f, 'info'), { notes: $('li-notes').value }, function (code, data) {
      if (!liFor || liFor !== f) return;
      $('li-save').disabled = false;
      if (code !== 200 || !data) {
        if (code === 404) { closeLoraInfo(); toast(f.title + ' is not on the console any more.', 5000); loadModels(null); return; }
        text($('li-err'), errText(code, data, 'Could not save'));
        return;
      }
      mergeModelInfo(f.l, data);
      closeLoraInfo();
      drawModels();
      toast('Saved the notes of ' + f.title + '.');
    }, 15000);
  }

  // ---- look up online
  // A model's file: done(kind) as lookupLora. Without a link to go by the console reads the whole file for
  // its SHA-256 first, which takes a while for a model of many GB.
  function lookupModel(m, done) {
    var key = 'model:' + m.model_path;
    loraBusy[key] = true;
    drawModels();
    req('POST', APP + '/models/lookup/' + encodePath(m.model_path), {}, function (code, data) {
      delete loraBusy[key];
      var kind;
      if (code === 200 && data) { mergeModelInfo(m, data); kind = 'found'; }
      else if (code === 404 && errCodeAny(data) === 'no_model') kind = 'gone';
      else if (code === 404) { mergeModelInfo(m, { lookup: 'not_found', preview: m.preview, preview_nsfw_level: m.preview_nsfw_level }); kind = 'none'; }
      else if (code === 502 || code === 0) kind = 'unreachable';
      else kind = 'error';
      drawModels();
      done(kind, code, data);
    }, 600000);
  }

  function lookupModelText(kind, title, code, data) {
    if (kind === 'found') return 'Found ' + title + '.';
    if (kind === 'none') return 'Civitai does not know ' + title + '. It may be a conversion (a GGUF) of a model that is there.';
    if (kind === 'gone') return title + ' is not on the console any more.';
    if (kind === 'unreachable') return 'The console cannot reach Civitai or Hugging Face. Try again later.';
    return errText(code, data, 'The lookup failed');
  }

  // Look up online in a model's ⋯ menu.
  function lookupModelOne(m, title) {
    if (loraBusy['model:' + m.model_path]) return;
    toast('Looking up ' + title + '…' + (m.info ? '' : ' Without a link the console reads the whole file first; that takes a while.'), 6000);
    lookupModel(m, function (kind, code, data) {
      toast(lookupModelText(kind, title, code, data), kind === 'found' ? 5000 : 8000);
      if (kind === 'gone') loadModels(null);
    });
  }

  // done(kind): found, none (Civitai does not know it), gone, unreachable, error
  function lookupLora(l, done) {
    loraBusy[l.path] = true;
    drawLoraList();
    req('POST', APP + '/loras/lookup/' + encodePath(l.path), {}, function (code, data) {
      delete loraBusy[l.path];
      var kind;
      if (code === 200 && data) { mergeLoraInfo(l, data); kind = 'found'; }
      else if (code === 404 && errCodeAny(data) === 'no_lora') kind = 'gone';
      else if (code === 404) { l.info = true; l.lookup = 'not_found'; kind = 'none'; }
      else if (code === 502 || code === 0) kind = 'unreachable';
      else kind = 'error';
      drawLoraList();
      drawLoraPicker();
      done(kind, code, data);
    }, 120000);
  }

  function lookupText(kind, l, code, data) {
    var n = l.name || loraName(l.path);
    if (kind === 'found') return 'Found ' + n + (l.trigger ? ': trigger words ' + l.trigger : '. It has no trigger words') + '.';
    if (kind === 'none') return 'Civitai does not know ' + n + '. It may be your own, or changed. Type its trigger words under Info.';
    if (kind === 'gone') return n + ' is not on the console any more.';
    if (kind === 'unreachable') return 'The console cannot reach Civitai or Hugging Face. Try again later.';
    return errText(code, data, 'The lookup failed');
  }

  function lookupOne(l) {
    if (loraBusy[l.path] || look) return;
    toast('Looking up ' + (l.name || loraName(l.path)) + '…', 4000);
    lookupLora(l, function (kind, code, data) {
      toast(lookupText(kind, l, code, data), kind === 'found' ? 5000 : 8000);
      if (kind === 'gone') loadLoras(null);
    });
  }

  // The ones Look up all asks about: no info yet, and not found online before.
  function lookupTodo() {
    var out = [], list = loraList || [];
    for (var i = 0; i < list.length; i++) if (!list[i].info && list[i].lookup !== 'not_found') out.push(list[i]);
    return out;
  }

  function drawLookAll() {
    var todo = lookupTodo();
    var on = loraTools() && !look && todo.length > 0;
    show('lookall', on, 'inline-block');
    if (on) text($('lookall'), 'Look up all (' + todo.length + ')');
  }

  function drawLookBox() {
    show('lookbox', !!look);
    if (!look) return;
    var n = look.list.length;
    text($('looktext'), look.stop ? 'Stopping after this one…'
      : 'Looking up ' + Math.min(look.i + 1, n) + ' of ' + n + ': ' + readable(look.list[Math.min(look.i, n - 1)].name || loraName(look.list[Math.min(look.i, n - 1)].path)));
    $('lookfill').style.width = Math.round(100 * look.i / n) + '%';
    $('lookstop').disabled = look.stop;
  }

  function lookupAll() {
    if (look) return;
    var todo = lookupTodo();
    if (!todo.length) return;
    look = { list: todo, i: 0, stop: false, found: 0, none: 0, fail: 0 };
    drawLookAll();
    drawLookBox();
    lookNext();
  }

  function lookNext() {
    if (!look) return;
    if (look.stop || look.i >= look.list.length) { lookEnd(''); return; }
    drawLookBox();
    var l = look.list[look.i];
    lookupLora(l, function (kind) {
      if (!look) return;
      look.i++;
      if (kind === 'found') look.found++;
      else if (kind === 'none') look.none++;
      else if (kind !== 'gone') look.fail++;
      if (kind === 'unreachable') { lookEnd('Cannot reach Civitai or Hugging Face from the console. Stopped. '); return; }
      lookNext();
    });
  }

  function lookEnd(why) {
    var r = look;
    look = null;
    show('lookbox', false);
    loadLoras(null);
    if (r) {
      var done = r.found + r.none + r.fail;
      toast(why + 'Looked up ' + done + ': ' + r.found + ' found, ' + r.none + ' not on Civitai' + (r.fail ? ', ' + r.fail + ' failed' : '') + '.', 8000);
    }
  }

  function initLoraInfo() {
    $('li-close').onclick = closeLoraInfo;
    $('li-save').onclick = saveLoraInfo;
    var tf = $('li-trigger');
    tf.onkeydown = function (e) {
      e = e || window.event;
      if (e.keyCode === 13) { liAddTrig(true); if (e.preventDefault) e.preventDefault(); return false; }
      return true;
    };
    tf.oninput = function () { if (tf.value.indexOf(',') >= 0) liAddTrig(false); };
    tf.onblur = function () { if (liFor && trim(tf.value)) liAddTrig(true); };
    $('li-look').onclick = function () {
      var f = liFor;
      if (!f || loraBusy[busyKey(f)]) return;
      $('li-look').disabled = true;
      text($('li-look'), 'Looking up…');
      text($('li-err'), f.model && !(f.data && (f.data.source || f.data.civitai || f.data.hf))
        ? 'Without a link the console reads the whole file first. That takes a while for a large model.' : '');
      var after = function (kind, code, data) {
        var msg = f.model ? lookupModelText(kind, f.title, code, data) : lookupText(kind, f.l, code, data);
        if (liFor !== f) { toast(msg, 6000); return; }
        $('li-look').disabled = false;
        text($('li-look'), 'Look up online');
        text($('li-err'), '');
        if (kind === 'found') drawInfo(f, data);
        else text($('li-err'), msg);
      };
      if (f.model) lookupModel(f.l, after); else lookupLora(f.l, after);
    };
    $('li-use').onclick = function () { if (liFor && liFor.pick !== null && liFor.pick >= 0) useExample(liFor, liFor.pick); };
    $('li-setprev').onclick = liSetPreview;
    $('li-dl').onclick = liSave;
    $('lookall').onclick = lookupAll;
    $('lookstop').onclick = function () { if (look) { look.stop = true; drawLookBox(); } };
  }
