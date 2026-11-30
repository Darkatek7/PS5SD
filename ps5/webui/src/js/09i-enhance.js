  // ---------- Enhance: the model's text encoder writes a fuller prompt ----------
  // POST /sdcpp/v1/txt_gen (since 1.11.0) writes text with the text encoder of the loaded model, as a job in
  // the queue of the images. Enhance under the prompt sends the prompt with an instruction, follows the job
  // (GET /sdcpp/v1/jobs/<id> every 2 s, the token count from the event stream too), puts the answer into the
  // prompt box and offers the old prompt back. The button is there only while /sdcpp/v1/capabilities says
  // that the model writes text and follows instructions (text_generation.available, llm.instruct).
  var ENH_SYSTEM = 'You write prompts for an image generator. Rewrite the user\'s description as one ' +
    'detailed prompt in English: the subject and what it does, the setting, the style or medium, the light, ' +
    'the colours and the composition. Keep every detail of the description, and add no writing or signs that ' +
    'it does not name. Describe only what can be seen. Write one flowing paragraph of at most 90 words, ' +
    'without headings or labels. Answer with the prompt alone.';
  // added only when the prompt has quotation marks: sent with every request, it made the models invent a
  // sign for each picture (docs/CONSOLE.md, 2026-11-30)
  var ENH_QUOTED = ' The words in quotation marks are writing in the picture: copy them letter for letter.';
  var ENH_TOKENS = 140;
  var enh = {
    can: false,      // the loaded model can do it
    llm: '',         // its text encoder, for the note: "Qwen3 4B"
    maxChars: 8000,  // the route's limit for all messages together
    maxTokens: 512,
    job: '',         // the text job this page follows; 'post' while the request is under way
    timer: 0,
    looking: false,  // a GET of the job is under way
    fails: 0,
    sent: '',        // the prompt box as it was when the job started
    source: '',      // the prompt the job rewrites (the one Undo gives back)
    keep: null,      // {front, words}: the __lora__ placeholders, which stay as typed
    stop: false,     // Stop was pressed
    queued: false,
    tokens: 0,
    total: 0,
    before: null,    // the prompt before Enhance, while the box still holds its answer; null: nothing to undo
    after: ''        // the answer in the box
  };

  // What /sdcpp/v1/capabilities says (22-server-info.js); null from a server without the route.
  function enhCaps(tg) {
    var llm = tg && tg.llm;
    enh.can = !!(tg && tg.available && llm && llm.instruct);
    // "Qwen3-VL 4B": the file's own name can be anything ("Qwen3Vl 4b Instruct")
    var arch = llm && llm.arch === 'qwen3vl' ? 'Qwen3-VL' : llm && llm.arch === 'qwen3' ? 'Qwen3' : '';
    enh.llm = arch ? arch + (llm.size ? ' ' + llm.size : '') : llm && llm.name ? String(llm.name) : '';
    var lim = tg && tg.limits;
    if (lim && lim.max_characters > 0) enh.maxChars = lim.max_characters;
    if (lim && lim.max_tokens > 0) enh.maxTokens = lim.max_tokens;
    drawEnh();
  }

  function drawEnh() {
    var run = !!enh.job, done = !run && enh.before !== null;
    show('prompt-enhance', enh.can || run, 'inline-flex');
    $('prompt-enhance').disabled = run;
    show('enh-note', run || done, 'flex');
    show('enh-stop', run, 'inline-flex');
    show('enh-undo', done, 'inline-flex');
    $('enh-stop').disabled = enh.stop;
    if (run) {
      text($('enh-text'), enh.stop ? 'Stopping…'
        : enh.queued ? 'Enhance waits for the job that runs…'
        : enh.tokens > 0 && enh.total > 0 ? 'Writing a fuller prompt… ' + enh.tokens + ' of up to ' + enh.total + ' tokens'
        : 'Writing a fuller prompt…');
    } else if (done) {
      text($('enh-text'), 'Written by the model\'s text encoder' + (enh.llm ? ' (' + enh.llm + ')' : '') + '.');
    }
  }

  // Every write to the prompt box ends in persist(): once the box no longer holds Enhance's answer, there is
  // nothing to undo.
  function enhPromptChanged() {
    if (enh.before !== null && $('prompt').value !== enh.after) { enh.before = null; enh.after = ''; drawEnh(); }
  }

  // The __lora__ and __lora:NAME__ placeholders stay as typed: they are cut out and put back afterwards (in
  // front when the prompt began with one, else at the end).
  function enhSplit(t) {
    var words = [], front = /^\s*__lora(:|__)/i.test(t);
    function take(m) { words.push(m); return ''; }
    var plain = t.replace(LORA_NAMED_RE, take).replace(/__lora__/gi, take);
    plain = trimmed(plain.replace(/\s*,(\s*,)+/g, ',').replace(/^[\s,]+|[\s,]+$/g, ''));
    return { plain: plain, front: front, words: words };
  }

  function enhJoin(textOut, keep) {
    if (!keep || !keep.words.length) return textOut;
    var w = keep.words.join(', ');
    return keep.front ? w + ', ' + textOut : textOut + ', ' + w;
  }

  // The answer as a prompt: without a think block, a "Prompt:" in front, markdown stars or quotation marks
  // around it, on one line. An answer the token limit cut ends at its last whole sentence.
  function enhClean(s, cut) {
    var t = String(s || '').replace(/<think>[\s\S]*?<\/think>/g, '').replace(/<think>[\s\S]*$/, '');
    t = trimmed(t.replace(/\s+/g, ' ').replace(/\*\*/g, ''));
    t = trimmed(t.replace(/^(?:(?:enhanced|rewritten|image|detailed|final)\s+)?prompt\s*:\s*/i, ''));
    var a = t.charAt(0), b = t.charAt(t.length - 1);
    if (t.length > 1 && ((a === '"' && b === '"') || (a === '“' && b === '”') || (a === '\'' && b === '\''))) {
      t = trimmed(t.substring(1, t.length - 1));
    }
    if (cut) {
      var end = Math.max(t.lastIndexOf('. '), t.lastIndexOf('! '), t.lastIndexOf('? '));
      if (!/[.!?]$/.test(t) && end > t.length * 0.4) t = t.substring(0, end + 1);
    }
    return t;
  }

  function enhStart() {
    if (enh.job || !enh.can) return;
    if (st.mdl && st.mdl.standby) { toast('No model is loaded. Pick or download one first.'); return; }
    var box = $('prompt').value;
    if (randomBooks()) {
      toast('Random prompt is on, so the prompt box is not used. Turn it off to enhance a prompt.', 6000);
      return;
    }
    // once more on its own answer: another version of the prompt it started from
    var source = enh.before !== null && box === enh.after ? enh.before : box;
    var parts = enhSplit(source);
    if (!parts.plain) { toast('Write a few words first: Enhance makes a fuller prompt of them.', 5000); return; }
    if (hasWildcard(parts.plain) || /__[A-Za-z0-9_-]{1,40}__/.test(parts.plain)) {
      toast('Enhance rewrites plain words. Take the {a|b} and __name__ placeholders out first.', 6000);
      return;
    }
    var system = ENH_SYSTEM + (/["\u201c\u201d\u201e\u00ab\u00bb]/.test(parts.plain) ? ENH_QUOTED : '');
    if (parts.plain.length + system.length > enh.maxChars) {
      toast('The prompt is too long for Enhance.', 5000);
      return;
    }
    enh.job = 'post';
    enh.sent = box;
    enh.source = source;
    enh.keep = { front: parts.front, words: parts.words };
    enh.stop = false;
    enh.queued = false;
    enh.tokens = 0;
    enh.total = Math.min(ENH_TOKENS, enh.maxTokens);
    enh.fails = 0;
    drawEnh();
    req('POST', '/sdcpp/v1/txt_gen', {
      messages: [{ role: 'system', content: system }, { role: 'user', content: parts.plain }],
      max_tokens: enh.total
    }, function (code, data) {
      if (code !== 202 || !data || !data.id) {
        enhEnd();
        if (code === 422) loadInfo();   // the model changed: the button follows the new one
        toast(errText(code, data, 'Could not start Enhance'), 6000);
        return;
      }
      enh.job = data.id;
      enh.queued = true;
      if (enh.stop) { enhCancel(); return; }
      enhLater(600);
    }, 30000);
  }

  function enhEnd() {
    clearTimeout(enh.timer);
    enh.job = '';
    enh.looking = false;
    enh.stop = false;
    drawEnh();
  }

  function enhLater(ms) {
    clearTimeout(enh.timer);
    enh.timer = setTimeout(enhLook, ms);
  }

  // The event stream names the job that runs with its step: for a text job the tokens it wrote.
  function enhProgress(d) {
    if (!enh.job || d.job !== enh.job) return;
    enh.queued = false;
    if (d.steps > 0) { enh.tokens = d.step; enh.total = d.steps; }
    drawEnh();
  }

  function enhLook() {
    var job = enh.job;
    if (!job || job === 'post' || enh.looking) return;
    enh.looking = true;
    req('GET', '/sdcpp/v1/jobs/' + job, null, function (code, data) {
      if (job !== enh.job) return;
      enh.looking = false;
      if (code === 404 || code === 410) { enhEnd(); toast('The server no longer has the Enhance job.', 5000); return; }
      if (code !== 200 || !data) {
        if (++enh.fails > 60) { enhEnd(); toast('Lost the connection to the server.', 5000); return; }
        enhLater(2000);
        return;
      }
      enh.fails = 0;
      if (data.status === 'completed') { enhDone(data.result || {}); return; }
      if (data.status === 'failed' || data.status === 'cancelled') {
        var stopped = enh.stop || data.status === 'cancelled';
        enhEnd();
        if (data.error && data.error.code === 'llm_unavailable') loadInfo();
        toast(stopped ? 'Enhance stopped. The prompt is as it was.' : errMessage(data) || 'Enhance failed.', stopped ? 3000 : 6000);
        return;
      }
      enh.queued = data.status === 'queued';
      var p = data.progress;
      if (!enh.queued && p && p.unit === 'tokens' && p.total > 0) { enh.tokens = p.completed || 0; enh.total = p.total; }
      drawEnh();
      enhLater(2000);
    }, 20000);
  }

  function enhDone(result) {
    var sent = enh.sent, source = enh.source, keep = enh.keep;
    enhEnd();
    var out = enhClean(result.text, result.finish_reason === 'length');
    if (!out || out === enhSplit(source).plain) { toast('Enhance wrote no new text. The prompt is as it was.', 5000); return; }
    if ($('prompt').value !== sent) {
      toast('The prompt changed while Enhance wrote, so its text was dropped.', 6000);
      return;
    }
    out = enhJoin(out, keep);
    $('prompt').value = out;
    enh.before = source;
    enh.after = out;
    persist();
    drawEnh();
  }

  function enhCancel() {
    var job = enh.job;
    if (!job) return;
    enh.stop = true;
    drawEnh();
    if (job === 'post') return;   // the request's answer cancels it
    req('POST', '/sdcpp/v1/jobs/' + job + '/cancel', {}, function () {
      if (job === enh.job) enhLater(300);
    }, 20000);
  }

  function enhUndo() {
    if (enh.before === null) return;
    var old = enh.before, mine = $('prompt').value === enh.after;
    enh.before = null;
    enh.after = '';
    if (mine) { $('prompt').value = old; persist(); toast('The prompt is as it was.'); }
    drawEnh();
    try { $('prompt').focus(); } catch (x) {}
  }

  // The page goes (closed, reloaded, another address): nobody would read the answer, and images would wait
  // behind it, so the job is cancelled. keepalive lets the request outlive the page.
  function enhLeave() {
    var job = enh.job;
    if (!job || job === 'post' || !window.fetch) return;
    try {
      window.fetch('/sdcpp/v1/jobs/' + job + '/cancel', {
        method: 'POST', keepalive: true, credentials: 'same-origin',
        headers: { 'X-PS5SD-Request': '1', 'Content-Type': 'application/json' }, body: '{}'
      });
    } catch (x) {}
  }

  function initEnhance() {
    if (window.addEventListener) window.addEventListener('pagehide', enhLeave);
    $('prompt-enhance').onclick = enhStart;
    $('enh-stop').onclick = enhCancel;
    $('enh-undo').onclick = enhUndo;
    drawEnh();
  }
