  // ---------- move the models and LoRAs to another drive, back them up and load them back ----------
  // They can live on the console's SSD (the folder /data/PS5SD), on extended storage (/mnt/ext0, /mnt/ext1) or on
  // a USB drive (/mnt/usb0 to usb7). GET /ps5sd/v1/app/storage tells where (models_on, loras_on) and the drives
  // they can go to (drives). Models and LoRAs can be on different drives. An older app has no loras_on: the page
  // then shows one line and no choice. POST /ps5sd/v1/app/storage/move {"to": "ext1", "what": ["loras"]} starts a
  // move (202). what is optional (models, loras, or both), GET follows it (its what says what moves) and DELETE
  // asks it to stop. The app unloads the model, copies each file and checks its size, switches the
  // folders, deletes the old copies and loads the model again. A failure or a cancel before the switch leaves
  // everything where it was. An older app answers 404 and every part of this stays hidden.
  // A newer app also has a backup: POST storage/copy {"to": "usb2", "what": ["loras", "presets"]} copies the
  // folders to a drive and changes nothing where they are, and POST storage/restore {"from": "usb2", "what": [...]}
  // copies the files that are missing back. Presets always live on the console: they are copied, never moved. The
  // three are one job at a time, and GET and DELETE storage/move follow and stop whichever runs (its mode says
  // which; none: a move). Such an app tells with has in each drive which kinds that drive holds.
  // bytes a second through ftpsrv, by the drive they go to, only for the time in the question (docs/CONSOLE.md,
  // 2026-11-29: 152.7 GB to the M.2 (ext1) at 212 MB/s on average, 84 MB/s to /data; 2026-12-05: a USB drive the
  // PS5 formatted as extended storage (ext0) took 72 MB/s, and gave 74 MB/s). A USB stick (usb0 to usb7) is not
  // measured: it depends on the stick.
  var MOVE_RATE = { ext1: 210e6, ext0: 72e6, console: 85e6 };
  var READ_RATE = { ext0: 72e6 };   // a drive that is slower to read from than the drive the files go to
  var MOVE_ROOM = 1e9;    // a drive needs this much free beyond the files
  var mv = {
    ok: null,        // the route exists (null = not asked yet)
    data: null,      // the last answer
    timer: 0,
    mine: false,     // this page started or saw the move that ran: it shows how it ended
    cancelling: false,
    busy: false,     // the POST is on its way
    noBackup: false  // a POST of copy or restore answered 404: no Copy here and Load until the page reloads
  };
  var mvPick = {};   // per drive id: which kinds are ticked for Move and Copy, { models: true }; kept across redraws
  var mvLoadPick = {};   // the same for Load from this drive
  var mvAsk = null;  // what the open dialog is about: { mode: 'move' | 'copy' | 'restore', what: [kinds] }
  var MOVE_KINDS = ['models', 'loras', 'presets'];

  function moveRunning(d) { return !!d && (d.state === 'preparing' || d.state === 'copying' || d.state === 'deleting'); }
  // A move (not a copy or a load) runs: it holds the model unloaded until its end. d: mv.data when left out.
  function moveHolds(d) { d = arguments.length ? d : mv.data; return moveRunning(d) && moveMode(d) === 'move'; }

  // A newer app that has the move: models_on and drives are in the storage answer.
  function moveOn() {
    var d = stor.ok ? stor.data : null;
    return !!d && !!d.models_on && !!d.drives && mv.ok !== false;
  }

  function driveKind(id) {
    var u = storDrive(id);
    if (u && u.kind) return u.kind;
    return id === 'console' ? 'console' : /^ext/.test(id) ? 'extended' : 'usb';
  }

  function driveName(id) {
    var k = driveKind(id);
    return k === 'console' ? 'the console' : (k === 'extended' ? 'extended storage ' : 'USB drive ') + id;
  }

  // The short name: 'the console' or the drive's id ('ext1').
  function driveShort(id) { return id === 'console' ? 'the console' : id; }

  // 'about 12 minutes'
  function spanText(sec) {
    sec = Math.max(0, Math.round(sec));
    if (sec < 90) return sec < 10 ? 'a few seconds' : sec + ' seconds';
    var m = Math.round(sec / 60);
    if (m < 90) return m + ' minutes';
    var h = Math.floor(m / 60);
    return h + (h === 1 ? ' hour ' : ' hours ') + (m % 60) + ' minutes';
  }

  function kindName(kind) { return kind === 'loras' ? 'LoRAs' : kind === 'presets' ? 'presets' : 'models'; }

  // 'a', 'a and b', 'a, b and c'
  function joinAnd(list) {
    return list.length < 2 ? list.join('') : list.slice(0, -1).join(', ') + ' and ' + list[list.length - 1];
  }

  // 'the models', 'the LoRAs and presets', 'the models, LoRAs and presets' for a list of kinds
  function whatPhrase(what) {
    var names = [];
    for (var i = 0; i < MOVE_KINDS.length; i++) if (what.indexOf(MOVE_KINDS[i]) >= 0) names.push(kindName(MOVE_KINDS[i]));
    return 'the ' + (joinAnd(names) || 'models');
  }

  function capFirst(s) { return s.charAt(0).toUpperCase() + s.slice(1); }

  // The kinds a state is about. An older app has no what: models and LoRAs.
  function moveWhat(m) {
    var w = m && m.what && m.what.length ? m.what : null, out = [];
    if (w) {
      for (var i = 0; i < MOVE_KINDS.length; i++) if (w.indexOf(MOVE_KINDS[i]) >= 0) out.push(MOVE_KINDS[i]);
    }
    return out.length ? out : ['models', 'loras'];
  }

  // 'move', 'copy' or 'restore'
  function moveMode(m) { return m && (m.mode === 'copy' || m.mode === 'restore') ? m.mode : 'move'; }
  function modeNoun(mode) { return mode === 'restore' ? 'load' : mode; }
  // 'to usb2' or, for a load, 'from usb2'
  function moveToFrom(m) { return moveMode(m) === 'restore' ? 'from ' + driveShort(m.from) : 'to ' + driveShort(m.to); }

  // A newer app that can copy and load: its drives say what they hold.
  function backupOn(d) {
    if (!d || !d.loras_on || mv.noBackup) return false;
    var list = d.drives || [];
    for (var i = 0; i < list.length; i++) if (Array.isArray(list[i].has)) return true;
    return false;
  }

  // Where this kind is: { drive, path, there }. An older app has one place for both. Presets are on the console.
  function kindOn(d, kind) {
    if (kind === 'presets') return { drive: 'console', path: '/data/PS5SD/presets', there: true };
    return kind === 'loras' && d.loras_on ? d.loras_on : d.models_on;
  }

  // The kinds a move can bring to this drive: those that are not on it yet.
  function moveKinds(d, id) {
    var out = [];
    if (kindOn(d, 'models').drive !== id) out.push('models');
    if (kindOn(d, 'loras').drive !== id) out.push('loras');
    return out;
  }

  // The kinds with a box for Move and Copy: those, and the presets for a copy to a drive.
  function copyKinds(d, id) {
    var out = moveKinds(d, id);
    if (backupOn(d) && id !== 'console') out.push('presets');
    return out;
  }

  // The ticked ones of those (all of them when the drive has no choice, or nothing was ticked yet).
  function chosenFor(d, id) {
    var ks = copyKinds(d, id), pick = mvPick[id] || {}, out = [];
    for (var i = 0; i < ks.length; i++) if (!d.loras_on || pick[ks[i]] !== false) out.push(ks[i]);
    return out;
  }

  // The ticked ones a move takes: presets never move.
  function movedFor(d, id) {
    return chosenFor(d, id).filter(function (k) { return k !== 'presets'; });
  }

  // The kinds this drive holds a copy of that can be loaded: they live elsewhere, on a drive that is there.
  function loadKinds(d, u) {
    var has = u.has || [], out = [];
    if (!backupOn(d)) return out;
    for (var i = 0; i < MOVE_KINDS.length; i++) {
      var k = MOVE_KINDS[i];
      if (has.indexOf(k) >= 0 && kindOn(d, k).drive !== u.id && !kindGone(d, k)) out.push(k);
    }
    return out;
  }

  function loadChosen(d, u) {
    var pick = mvLoadPick[u.id] || {};
    return loadKinds(d, u).filter(function (k) { return pick[k] !== false; });
  }

  function kindGone(d, kind) { return kindOn(d, kind).there === false; }

  // The kinds of this list whose drive is not there, and the others.
  function splitGone(d, kinds, gone) {
    var out = [];
    for (var i = 0; i < kinds.length; i++) if (kindGone(d, kinds[i]) === gone) out.push(kinds[i]);
    return out;
  }

  function movedBytes(kinds) {
    var u = stor.ok && stor.data ? stor.data.used || {} : {}, n = 0;
    kinds = kinds || ['models', 'loras'];
    for (var i = 0; i < kinds.length; i++) n += Number(u[kinds[i]]) || 0;
    return n;
  }

  // ---- the state of the move
  function moveCheck() {
    if (moveRunning(mv.data) && mv.timer) return;   // the poll runs
    req('GET', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) setMove(data);
      else if (absent(code)) { mv.ok = false; drawStorage(); }
    }, 8000);
  }

  // cb(true) when a move runs now: it unloads the model on purpose and loads it again at its end, so no model
  // is no failure then (13-models.js, 14-presets.js). The page's own state, else the app's answer: the move
  // may come from another page or the API.
  function moveUnloads(cb) {
    if (moveHolds(mv.data) || mv.ok === false) { cb(moveHolds(mv.data)); return; }
    req('GET', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data && typeof data.state === 'string') { setMove(data); cb(moveHolds(data)); return; }
      if (absent(code)) mv.ok = false;
      cb(false);
    }, 8000);
  }

  function movePoll() {
    req('GET', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) { setMove(data); return; }
      if (absent(code)) { mv.ok = false; drawStorage(); return; }
      mv.timer = setTimeout(movePoll, 4000);   // the console did not answer: try again
    }, 8000);
  }

  function endToast(m) {
    var mode = moveMode(m), ph = capFirst(whatPhrase(moveWhat(m)));
    if (m.state === 'done') {
      return (mode === 'copy' ? ph + ' are copied to ' + driveShort(m.to) + '.'
        : mode === 'restore' ? ph + ' from ' + driveShort(m.from) + ' are loaded.'
        : ph + ' are on ' + driveName(m.to) + '.') + (m.warning ? ' ' + m.warning : '');
    }
    if (m.state === 'cancelled') {
      return mode === 'move' ? 'The move was cancelled. Everything is where it was.'
        : 'The ' + modeNoun(mode) + ' ' + moveToFrom(m) + ' was cancelled.';
    }
    return 'The ' + modeNoun(mode) + ' failed' + (m.error ? ': ' + m.error : '.');
  }

  // A new answer: draw it, poll every 2 s while it runs, tell the end and reload what the job changed.
  function setMove(data) {
    if (!data || typeof data.state !== 'string') return;
    var wasRun = moveRunning(mv.data), run = moveRunning(data);
    mv.ok = true;
    mv.data = data;
    clearTimeout(mv.timer);
    mv.timer = 0;
    if (run) {
      mv.mine = true;
      mv.timer = setTimeout(movePoll, 2000);
    } else {
      mv.cancelling = false;
      if (wasRun) {
        toast(endToast(data), data.state === 'done' ? 6000 : 9000);
        loadStorage(null);   // the folders and the free space are new
        loadModels(null);
        loadLoras(null);
        loadCatalog();
      }
    }
    if (run !== wasRun) { drawStorage(); drawCurrent(); } else { drawMoveBox(); drawMoveBanner(); }
  }

  // ---- start and stop
  // The text for a drive that is not there: nothing is copied of these kinds.
  function goneBody(d, kinds, id, all) {
    var drives = [], out = [];
    for (var i = 0; i < kinds.length; i++) {
      var dr = kindOn(d, kinds[i]).drive;
      if (drives.indexOf(dr) < 0) drives.push(dr);
    }
    for (var j = 0; j < drives.length; j++) {
      var ks = [];
      for (var k = 0; k < kinds.length; k++) if (kindOn(d, kinds[k]).drive === drives[j]) ks.push(kinds[k]);
      var ph = whatPhrase(ks);
      out.push('The drive ' + drives[j] + ' is not there, so nothing is copied' + (all ? '' : ' of ' + ph) + '. From now on the app uses ' +
        (ks.length > 1 ? 'the folders PS5SD/models and PS5SD/loras' : 'the folder PS5SD/' + ks[0]) + ' on ' + driveName(id) + '. ' +
        capFirst(ph) + ' on ' + drives[j] + ' stay on it: plug it in later and move to it again to use them.');
    }
    return out.join('\n');
  }

  // The confirm box of the three. OK goes to startMove (dlgFor.move, as 14-presets.js has it).
  function openMoveDlg(id, ask, title, lines, ok) {
    mvAsk = ask;
    dlgFor = { move: id };
    dlgFrom = document.activeElement;
    text($('dlg-title'), title);
    text($('dlg-body'), lines.join('\n'));
    $('dlg-body').style.whiteSpace = 'pre-line';
    $('dlg-ok').className = 'on';
    $('dlg-ok').disabled = false;
    $('dlg-cancel').disabled = false;
    text($('dlg-ok'), ok);
    show('dlg', true, 'flex');
    $('dlg-cancel').focus();
  }

  // 'This takes about 3 minutes (about 85 MB/s).'
  // from: the drives the files come from; the slowest of them and id sets the pace.
  function timeLine(id, need, from) {
    var rate = MOVE_RATE[id] || 0;
    for (var i = 0; from && i < from.length; i++) {
      if (from[i].indexOf('usb') === 0) rate = 0;
      else if (READ_RATE[from[i]]) rate = Math.min(rate, READ_RATE[from[i]]);
    }
    return rate ? 'This takes about ' + spanText(need / rate) + ' (about ' + Math.round(rate / 1e6) + ' MB/s).'
      : 'How long it takes depends on the drive: a USB drive is much slower than the M.2 SSD.';
  }

  function askMove(id) {
    var d = stor.data, u = d.used || {}, free = storDrive(id) ? storDrive(id).free : null;
    var chosen = movedFor(d, id);
    if (!chosen.length) return;
    var gone = splitGone(d, chosen, true), here = splitGone(d, chosen, false), all = !here.length;
    var ask = { mode: 'move', what: chosen };
    var title = (all ? 'Use ' + driveName(id) : 'Move ' + whatPhrase(chosen) + ' to ' + driveName(id)) + '?';
    var lines = [];
    if (gone.length) lines.push(goneBody(d, gone, id, all));
    if (all) { openMoveDlg(id, ask, title, lines, 'Use it'); return; }
    var need = movedBytes(here), srcs = [], from = [];
    for (var i = 0; i < here.length; i++) {
      var dr = kindOn(d, here[i]).drive;
      if (srcs.indexOf(dr) < 0) srcs.push(dr);
    }
    if (srcs.length === 1 && here.length === 2) {
      from.push(bytes(need) + ' (' + bytes(u.models) + ' of models, ' + bytes(u.loras) + ' of LoRAs) from ' + driveName(srcs[0]));
    } else {
      for (var k = 0; k < here.length; k++) {
        from.push(bytes(u[here[k]]) + ' of ' + kindName(here[k]) + ' from ' + driveName(kindOn(d, here[k]).drive));
      }
    }
    lines.push('Moves ' + from.join(', ') + '.');
    if (typeof free === 'number') lines.push('Free on ' + driveShort(id) + ': ' + bytes(free) + '.');
    lines.push(timeLine(id, need, srcs));
    lines.push('No images can be made while they move. The model is unloaded and loads again afterwards.');
    lines.push('If the move stops, the files stay where they are.');
    openMoveDlg(id, ask, title, lines, 'Move');
  }

  // The kinds of this list by the drive they are on: [{ drive: 'console', kinds: [...] }].
  function byDrive(d, kinds) {
    var out = [];
    for (var i = 0; i < kinds.length; i++) {
      var dr = kindOn(d, kinds[i]).drive, g = null;
      for (var j = 0; j < out.length; j++) if (out[j].drive === dr) g = out[j];
      if (!g) { g = { drive: dr, kinds: [] }; out.push(g); }
      g.kinds.push(kinds[i]);
    }
    return out;
  }

  function askCopy(id) {
    var d = stor.data, u = d.used || {}, free = storDrive(id) ? storDrive(id).free : null;
    var chosen = chosenFor(d, id), here = splitGone(d, chosen, false), gone = splitGone(d, chosen, true);
    if (!here.length) return;
    var lines = [];
    var from = byDrive(d, here).map(function (g) {
      return joinAnd(g.kinds.map(function (k) { return bytes(u[k]) + ' of ' + kindName(k); })) + ' from ' + driveName(g.drive);
    });
    lines.push('Copies ' + from.join('; ') + '.');
    byDrive(d, gone).forEach(function (g) {
      lines.push('The drive ' + g.drive + ' is not there, so ' + whatPhrase(g.kinds) + ' are not copied.');
    });
    if (typeof free === 'number') lines.push('Free on ' + driveShort(id) + ': ' + bytes(free) + '.');
    lines.push(timeLine(id, movedBytes(here), byDrive(d, here).map(function (g) { return g.drive; })));
    lines.push('Nothing on the console changes. Images can be made meanwhile; downloads and uploads cannot start until it is done.');
    lines.push('Files of 16 MB or more that are on ' + driveShort(id) + ' already with the same size are skipped.');
    openMoveDlg(id, { mode: 'copy', what: here }, 'Copy ' + whatPhrase(here) + ' to ' + driveName(id) + '?', lines, 'Copy');
  }

  function askLoad(id) {
    var d = stor.data, u = storDrive(id);
    var chosen = u ? loadChosen(d, u) : [];
    if (!chosen.length) return;
    var lines = byDrive(d, chosen).map(function (g) {
      return capFirst(whatPhrase(g.kinds)) + ' go to ' + driveName(g.drive) + '.';
    });
    lines.push('Only files that are missing are copied; a file that is there is never overwritten. Images can be made meanwhile; ' +
      'downloads and uploads cannot start until it is done.');
    openMoveDlg(id, { mode: 'restore', what: chosen }, 'Load ' + whatPhrase(chosen) + ' from ' + driveShort(id) + '?', lines, 'Load');
  }

  // OK in the dialog: id is the drive moved or copied to, or loaded from.
  function startMove(id) {
    var d = stor.data, ask = mvAsk || { mode: 'move', what: ['models', 'loras'] }, mode = ask.mode, what = ask.what;
    var body = mode === 'restore' ? { from: id } : { to: id };
    if (mode !== 'move' || (d && d.loras_on)) body.what = what.slice();
    $('dlg-ok').disabled = true;
    $('dlg-cancel').disabled = true;
    text($('dlg-ok'), 'Starting…');
    req('POST', APP + '/storage/' + mode, body, function (code, data) {
      closeDlg();
      if (code === 202 || code === 200) {
        delete (mode === 'restore' ? mvLoadPick : mvPick)[id];   // the next one starts with all ticked again
        mv.mine = true;
        toast(mode === 'move' ? 'Moving ' + whatPhrase(what) + ' to ' + driveShort(id) + '. No images can be made until it is done.'
          : (mode === 'copy' ? 'Copying ' + whatPhrase(what) + ' to ' : 'Loading ' + whatPhrase(what) + ' from ') + driveShort(id) +
            '. Downloads and uploads cannot start until it is done.', 6000);
        // a few small files can be done before the answer: the end is told and the lists reload as after a poll
        if (data && !moveRunning(data)) mv.data = { state: 'preparing' };
        setMove(data);
        return;
      }
      if (mode !== 'move' && absent(code)) {
        mv.noBackup = true;
        toast('This app cannot do that yet.', 6000);
        drawStorage();
        return;
      }
      toast(errText(code, data, 'Could not start the ' + modeNoun(mode)), 9000);
      if (code === 409) moveCheck();
    }, 20000);
  }

  function cancelMove() {
    var noun = modeNoun(moveMode(mv.data));
    mv.cancelling = true;
    drawMoveBox();
    req('DELETE', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) setMove(data);
      else { mv.cancelling = false; toast(errText(code, data, 'Could not cancel the ' + noun), 6000); drawMoveBox(); }
    }, 15000);
  }

  // ---- the Settings card
  function moveSummary(m) {
    var n = Number(m.files_done) || 0, t = Number(m.files_total) || 0, sk = Number(m.skipped) || 0;
    return n + ' of ' + t + (t === 1 ? ' file' : ' files') + (sk ? ', ' + sk + ' already there' : '');
  }

  function movePct(m) {
    var t = Number(m.bytes_total) || 0;
    return t > 0 ? Math.max(0, Math.min(100, Math.round((Number(m.bytes_done) || 0) * 100 / t))) : 0;
  }

  // The text of the warning in a drive's row, or ''. Only a warning: files that are on the drive already (an
  // earlier move that stopped) need no room, and the app checks what is left to copy.
  function fitWarning(d, u, chosen) {
    var here = splitGone(d, chosen, false);
    if (!here.length || typeof u.free !== 'number') return '';
    var need = movedBytes(here);
    if (u.free >= need + MOVE_ROOM) return '';
    return 'This may not fit: ' + (here.length > 1 ? 'all of them need ' : whatPhrase(here) + ' need ') + bytes(need + MOVE_ROOM) +
      ' (the files and 1 GB more), ' + bytes(u.free) + ' are free. Files that are there already from ' +
      (backupOn(stor.data) ? 'an earlier move or copy' : 'a move that stopped') + ' are not copied again when they are the same.';
  }

  function drawWhere(id, label, o) {
    text($(id), label + (label ? 'on ' : 'On ') + driveName(o.drive) + ' (' + o.path + ')');
    $(id).className = 'stline' + (o.there === false ? ' low' : '');
  }

  // A checkbox for a kind; pick keeps what is ticked.
  function kindBox(pick, kind, label, changed) {
    var lab = el('label', 'opt'), cb = document.createElement('input');
    cb.type = 'checkbox';
    cb.checked = pick[kind] !== false;
    cb.onchange = function () { pick[kind] = cb.checked; changed(); };
    lab.appendChild(cb);
    lab.appendChild(el('span', '', label));
    return lab;
  }

  // The boxes of the kinds that are not on this drive, with Move here and Copy here.
  function moveActions(row, d, u, run) {
    var newer = !!d.loras_on, ks = copyKinds(d, u.id), warn = el('div', 'cpline bad', '');
    var b = moveKinds(d, u.id).length ? actionButton('', function () { askMove(u.id); }) : null;
    var c = backupOn(d) ? actionButton('Copy here', function () { askCopy(u.id); }) : null;
    function upd() {
      var chosen = chosenFor(d, u.id), moved = movedFor(d, u.id), why = fitWarning(d, u, chosen);
      if (b) {
        var all = moved.length > 0 && !splitGone(d, moved, false).length;
        text(b, all ? 'Use this drive instead' : newer ? 'Move here' : 'Move models and LoRAs here');
        b.disabled = run || !moved.length;
      }
      if (c) {
        // nothing to copy of kinds whose drive is gone
        c.style.display = chosen.length && !splitGone(d, chosen, false).length ? 'none' : '';
        c.disabled = run || !chosen.length;
      }
      text(warn, why);
      warn.style.display = why ? '' : 'none';
    }
    if (newer) {
      var pick = mvPick[u.id] || (mvPick[u.id] = {});
      for (var i = 0; i < ks.length; i++) {
        row.appendChild(kindBox(pick, ks[i], capFirst(kindName(ks[i])) + ' (' + bytes(movedBytes([ks[i]])) + ')', upd));
      }
    }
    if (b) row.appendChild(b);
    if (c) row.appendChild(c);
    row.appendChild(warn);
    upd();
  }

  // What a copy on this drive holds, with Load from this drive.
  function loadActions(row, d, u, run) {
    var ks = loadKinds(d, u), line = el('div', 'mvload'), pick = mvLoadPick[u.id] || (mvLoadPick[u.id] = {});
    var b = actionButton('Load from this drive', function () { askLoad(u.id); });
    function upd() { b.disabled = run || !loadChosen(d, u).length; }
    line.appendChild(el('span', '', 'A copy on this drive:'));
    for (var i = 0; i < ks.length; i++) line.appendChild(kindBox(pick, ks[i], capFirst(kindName(ks[i])), upd));
    row.appendChild(line);
    row.appendChild(b);
    upd();
  }

  // A row for a drive: what can be moved or copied to it, and what can be loaded from it.
  function moveRow(d, u, run) {
    var row = el('div', 'usbdrive'), head = el('div', 'usbhead');
    head.appendChild(el('span', '', capFirst(driveName(u.id))));
    head.appendChild(el('span', '', typeof u.free === 'number' ? bytes(u.free) + ' free' : ''));
    row.appendChild(head);
    if (copyKinds(d, u.id).length) moveActions(row, d, u, run);
    if (loadKinds(d, u).length) loadActions(row, d, u, run);
    return row;
  }

  // Where they are, and a row for each other drive.
  function drawMoveParts() {
    var d = stor.ok ? stor.data : null, on = moveOn();
    show('st-models', on);
    if (!on) { drawMoveBanner(); return; }
    var mo = d.models_on, lo = kindOn(d, 'loras'), run = moveRunning(mv.data), box = $('st-drives'), list = d.drives || [], shown = 0;
    var split = !!d.loras_on && lo.drive !== mo.drive;
    drawWhere('st-where', split ? 'Models: ' : '', mo);
    show('st-where2', split);
    if (split) drawWhere('st-where2', 'LoRAs: ', lo);
    var gk = splitGone(d, ['models', 'loras'], true);
    show('st-gone', gk.length > 0);
    if (gk.length) {
      var ds = [];
      for (var g = 0; g < gk.length; g++) if (ds.indexOf(kindOn(d, gk[g]).drive) < 0) ds.push(kindOn(d, gk[g]).drive);
      var ph = whatPhrase(gk);
      text($('st-gone'), 'The drive with ' + ph + ' (' + ds.join(' and ') + ') is not there. Plug it in (or check the extended storage) and press Refresh. ' +
        capFirst(ph) + ' stay hidden until then. To give that drive up, move them to another one below: nothing is copied then, and the app uses that drive\'s folders.');
    }
    clear(box);
    for (var i = 0; i < list.length; i++) {
      if (!copyKinds(d, list[i].id).length && !loadKinds(d, list[i]).length) continue;
      box.appendChild(moveRow(d, list[i], run));
      shown++;
    }
    if (!shown) box.appendChild(el('p', 'hint', 'No other drive is there. Plug in a USB drive, or add extended storage, then press Refresh.'));
    else if (backupOn(d)) {
      box.appendChild(el('p', 'hint', 'Move here: the files leave the old drive, and the app reads them from the new one. ' +
        'Copy here: a backup; nothing changes where they are now. ' +
        'Load from this drive: copies a backup back and never overwrites a file that is there.'));
    }
    drawMoveBox();
    drawMoveBanner();
  }

  // How a finished one ended.
  function endLine(m) {
    var mode = moveMode(m), to = driveShort(m.to), s = moveSummary(m);
    var size = (m.bytes_total ? ', ' + bytes(m.bytes_total) : '') + (m.seconds ? ' in ' + spanText(m.seconds) : '') + '.';
    if (mode === 'restore') {
      var from = driveShort(m.from), sk = Number(m.skipped) || 0, t = Number(m.files_total) || 0;
      if (m.state === 'done') {
        // files_done counts the skipped ones too
        return el('div', 'cpline', 'Loaded from ' + from + ': ' + Math.max(0, (Number(m.files_done) || 0) - sk) + ' of ' + t +
          (t === 1 ? ' file' : ' files') + (sk ? ', ' + sk + (sk === 1 ? ' was' : ' were') + ' there already' : '') + size);
      }
      if (m.state === 'cancelled') return el('div', 'cpline', 'The load from ' + from + ' was cancelled. The files loaded so far stay.');
      if (m.state === 'failed') {
        return el('div', 'cpline bad', 'The load from ' + from + ' failed' + (m.error ? ': ' + m.error : '.') + ' The files loaded so far stay.');
      }
      return null;
    }
    if (m.state === 'done') return el('div', 'cpline', (mode === 'copy' ? 'Copied to ' : 'Moved to ') + to + ': ' + s + size);
    var same = mode === 'copy' ? ' Nothing changed where the files are.' : ' Everything is where it was.';
    var stay = ' Complete copies stay on ' + to + (mode === 'copy' ? '.' : ' and are skipped next time.');
    if (m.state === 'cancelled') return el('div', 'cpline', 'The ' + mode + ' to ' + to + ' was cancelled.' + same + stay);
    if (m.state === 'failed') {
      return el('div', 'cpline bad', 'The ' + mode + ' to ' + to + ' failed' + (m.error ? ': ' + m.error : '.') +
        same + (Number(m.files_done) > 0 ? stay : ''));
    }
    return null;
  }

  // The progress while it runs, and how the last one ended.
  function drawMoveBox() {
    var box = $('st-mvbox'), m = mv.data;
    clear(box);
    if (!moveOn() || !m) return;
    var run = moveRunning(m), mode = moveMode(m);
    if (run) {
      var head = el('div', 'usbhead');
      head.appendChild(el('span', '', m.state === 'preparing' ? 'Getting ready to ' + modeNoun(mode) + ' ' + moveToFrom(m) + '…'
        : m.state === 'deleting' ? 'Deleting the old copies…'
        : (mode === 'copy' ? 'Copying ' : mode === 'restore' ? 'Loading ' : 'Moving ') + moveToFrom(m) + ': ' + moveSummary(m)));
      box.appendChild(head);
      var bar = el('div', 'bar' + (m.state === 'copying' ? '' : ' ind'));
      bar.appendChild(el('div', ''));
      bar.firstChild.style.width = (m.state === 'copying' ? movePct(m) : 100) + '%';
      box.appendChild(bar);
      if (m.state === 'copying') {
        var done = Number(m.bytes_done) || 0, total = Number(m.bytes_total) || 0, secs = Number(m.seconds) || 0;
        var left = done > 0 && secs >= 10 && total > done ? ', about ' + spanText((total - done) * secs / done) + ' left' : '';
        box.appendChild(el('div', 'cpline', bytes(done) + ' of ' + bytes(total) + left));
        if (m.file) box.appendChild(el('div', 'cpline mvfile', m.file));
      }
      if (m.state !== 'deleting') {
        var c = actionButton(mv.cancelling ? 'Cancelling…' : 'Cancel the ' + modeNoun(mode), cancelMove);
        c.disabled = mv.cancelling;
        c.className = 'mvcancel';
        box.appendChild(c);
      }
      box.appendChild(el('p', 'hint', mode === 'move' ? 'No images can be made until it is done.' : 'Downloads and uploads cannot start until it is done.'));
      return;
    }
    if (!mv.mine && m.state !== 'failed') return;
    var line = endLine(m);
    if (line) box.appendChild(line);
    if (m.warning) box.appendChild(el('p', 'hint bad', m.warning));
  }

  // On the Models tab: a short note while the models move, are copied or are loaded.
  function drawMoveBanner() {
    var m = mv.data, on = moveOn() && moveRunning(m);
    show('mvbanner', on);
    if (!on) return;
    var t = Number(m.bytes_total) || 0, d = Number(m.bytes_done) || 0;
    var mode = moveMode(m);
    text($('mvbtext'), capFirst(whatPhrase(moveWhat(m))) + ' are being ' + (mode === 'copy' ? 'copied ' : mode === 'restore' ? 'loaded ' : 'moved ') +
      moveToFrom(m) + (m.state === 'copying' ? ': ' + bytes(d) + ' of ' + bytes(t)
      : m.state === 'deleting' ? ': deleting the old copies' : ': getting ready'));
    $('mvbfill').style.width = (m.state === 'copying' ? movePct(m) : m.state === 'deleting' ? 100 : 0) + '%';
  }
