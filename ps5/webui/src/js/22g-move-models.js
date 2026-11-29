  // ---------- move the models and LoRAs to another drive ----------
  // They can live on the console's SSD (the folder /data/PS5SD), on extended storage (/mnt/ext0, /mnt/ext1) or on
  // a USB drive (/mnt/usb0 to usb7). GET /ps5sd/v1/app/storage tells where (models_on) and the drives they can go
  // to (drives). POST /ps5sd/v1/app/storage/move {"to": "ext1"} starts a move of all of them (202), GET follows it
  // and DELETE asks it to stop. The app unloads the model, copies each file and checks its size, switches the
  // folders, deletes the old copies and loads the model again. A failure or a cancel before the switch leaves
  // everything where it was. An older app answers 404 and every part of this stays hidden.
  // bytes a second through ftpsrv, by the kind of drive they go to, only for the time in the question
  // (docs/CONSOLE.md, 2026-11-29: 152.7 GB to the M.2 at 212 MB/s on average, 84 MB/s to /data).
  // A USB drive is not measured.
  var MOVE_RATE = { extended: 210e6, console: 85e6 };
  var MOVE_ROOM = 1e9;    // a drive needs this much free beyond the files
  var mv = {
    ok: null,        // the route exists (null = not asked yet)
    data: null,      // the last answer
    timer: 0,
    mine: false,     // this page started or saw the move that ran: it shows how it ended
    cancelling: false,
    busy: false      // the POST is on its way
  };

  function moveRunning(d) { return !!d && (d.state === 'preparing' || d.state === 'copying' || d.state === 'deleting'); }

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

  function movedBytes() {
    var u = stor.ok && stor.data ? stor.data.used || {} : {};
    return (Number(u.models) || 0) + (Number(u.loras) || 0);
  }

  // ---- the state of the move
  function moveCheck() {
    if (moveRunning(mv.data) && mv.timer) return;   // the poll runs
    req('GET', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) setMove(data);
      else if (absent(code)) { mv.ok = false; drawStorage(); }
    }, 8000);
  }

  function movePoll() {
    req('GET', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) { setMove(data); return; }
      if (absent(code)) { mv.ok = false; drawStorage(); return; }
      mv.timer = setTimeout(movePoll, 4000);   // the console did not answer: try again
    }, 8000);
  }

  // A new answer: draw it, poll every 2 s while it runs, tell the end and reload what the move changed.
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
        toast(data.state === 'done' ? 'The models and LoRAs are on ' + driveName(data.to) + '.' + (data.warning ? ' ' + data.warning : '')
          : data.state === 'cancelled' ? 'The move was cancelled. Everything is where it was.'
          : 'The move failed' + (data.error ? ': ' + data.error : '.'), data.state === 'done' ? 6000 : 9000);
        loadStorage(null);   // the folders and the free space are new
        loadModels(null);
        loadLoras(null);
        loadCatalog();
      }
    }
    if (run !== wasRun) drawStorage(); else { drawMoveBox(); drawMoveBanner(); }
  }

  // ---- start and stop
  function askMove(id) {
    var d = stor.data, u = d.used || {}, need = movedBytes(), free = storDrive(id) ? storDrive(id).free : null;
    dlgFor = { move: id };
    dlgFrom = document.activeElement;
    var gone = d.models_on.there === false;
    text($('dlg-title'), (gone ? 'Use ' : 'Move the models and LoRAs to ') + driveName(id) + '?');
    if (gone) {
      text($('dlg-body'), 'The drive ' + d.models_on.drive + ' is not there, so nothing is copied. From now on the app uses the folders PS5SD/models ' +
        'and PS5SD/loras on ' + driveName(id) + '. The models on ' + d.models_on.drive + ' stay on it: plug it in later and move to it again to use them.');
      $('dlg-body').style.whiteSpace = 'pre-line';
      $('dlg-ok').className = 'on';
      $('dlg-ok').disabled = false;
      $('dlg-cancel').disabled = false;
      text($('dlg-ok'), 'Use it');
      show('dlg', true, 'flex');
      $('dlg-cancel').focus();
      return;
    }
    var lines = ['Moves ' + bytes(need) + ' (' + bytes(u.models) + ' of models, ' + bytes(u.loras) + ' of LoRAs) from ' + driveName(d.models_on.drive) + '.'];
    if (typeof free === 'number') lines.push('Free on ' + driveShort(id) + ': ' + bytes(free) + '.');
    var to = storDrive(id), rate = to ? MOVE_RATE[to.kind] : 0;
    lines.push(rate ? 'This takes about ' + spanText(need / rate) + ' (about ' + Math.round(rate / 1e6) + ' MB/s).'
      : 'How long it takes depends on the drive: a USB drive is much slower than the M.2 SSD.');
    lines.push('No images can be made while they move. The model is unloaded and loads again afterwards.');
    lines.push('If the move stops, the files stay where they are.');
    text($('dlg-body'), lines.join('\n'));
    $('dlg-body').style.whiteSpace = 'pre-line';
    $('dlg-ok').className = 'on';
    $('dlg-ok').disabled = false;
    $('dlg-cancel').disabled = false;
    text($('dlg-ok'), 'Move');
    show('dlg', true, 'flex');
    $('dlg-cancel').focus();
  }

  function startMove(id) {
    $('dlg-ok').disabled = true;
    $('dlg-cancel').disabled = true;
    text($('dlg-ok'), 'Starting…');
    req('POST', APP + '/storage/move', { to: id }, function (code, data) {
      closeDlg();
      if (code === 202 || code === 200) {
        mv.mine = true;
        toast('Moving the models and LoRAs to ' + driveShort(id) + '. No images can be made until it is done.', 6000);
        setMove(data);
        return;
      }
      toast(errText(code, data, 'Could not start the move'), 9000);
      if (code === 409) moveCheck();
    }, 20000);
  }

  function cancelMove() {
    mv.cancelling = true;
    drawMoveBox();
    req('DELETE', APP + '/storage/move', null, function (code, data) {
      if (code === 200 && data) setMove(data);
      else { mv.cancelling = false; toast(errText(code, data, 'Could not cancel the move'), 6000); drawMoveBox(); }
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

  // Where they are, and a row for each other drive.
  function drawMoveParts() {
    var d = stor.ok ? stor.data : null, on = moveOn();
    show('st-models', on);
    if (!on) { drawMoveBanner(); return; }
    var mo = d.models_on, run = moveRunning(mv.data), need = movedBytes(), box = $('st-drives'), list = d.drives || [], shown = 0;
    text($('st-where'), 'On ' + driveName(mo.drive) + ' (' + mo.path + ')');
    $('st-where').className = 'stline' + (mo.there === false ? ' low' : '');
    show('st-gone', mo.there === false);
    if (mo.there === false) {
      text($('st-gone'), 'The drive with the models and LoRAs (' + mo.drive + ') is not there. Plug it in (or check the extended storage) and press Refresh. The models stay hidden until then. To give that drive up, move them to another one below: nothing is copied then, and the app uses that drive\'s folders.');
    }
    clear(box);
    for (var i = 0; i < list.length; i++) {
      if (list[i].id === mo.drive) continue;
      (function (u) {
        var row = el('div', 'usbdrive');
        var head = el('div', 'usbhead');
        var nm = driveName(u.id);
        head.appendChild(el('span', '', nm.charAt(0).toUpperCase() + nm.slice(1)));
        head.appendChild(el('span', '', typeof u.free === 'number' ? bytes(u.free) + ' free' : ''));
        row.appendChild(head);
        var b = actionButton(mo.there === false ? 'Use this drive instead' : 'Move models and LoRAs here', function () { askMove(u.id); });
        // only a warning: files that are on the drive already (an earlier move that stopped) need no room,
        // and the app checks what is left to copy
        var why = '';
        if (mo.there !== false && typeof u.free === 'number' && u.free < need + MOVE_ROOM) {
          why = 'This may not fit: all of them need ' + bytes(need + MOVE_ROOM) + ' (the files and 1 GB more), ' + bytes(u.free) +
            ' are free. Files that are there already from a move that stopped are not copied again.';
        }
        b.disabled = run;
        row.appendChild(b);
        if (why) row.appendChild(el('div', 'cpline bad', why));
        box.appendChild(row);
        shown++;
      })(list[i]);
    }
    if (!shown) box.appendChild(el('p', 'hint', 'No other drive is there. Plug in a USB drive, or add extended storage, then press Refresh.'));
    drawMoveBox();
    drawMoveBanner();
  }

  // The progress while it runs, and how the last one ended.
  function drawMoveBox() {
    var box = $('st-mvbox'), m = mv.data;
    clear(box);
    if (!moveOn() || !m) return;
    var run = moveRunning(m), to = driveShort(m.to);
    if (run) {
      var head = el('div', 'usbhead');
      head.appendChild(el('span', '', m.state === 'preparing' ? 'Getting ready to move to ' + to + '…'
        : m.state === 'deleting' ? 'Deleting the old copies on ' + driveName(m.from) + '…'
        : 'Moving to ' + to + ': ' + moveSummary(m)));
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
        var c = actionButton(mv.cancelling ? 'Cancelling…' : 'Cancel the move', cancelMove);
        c.disabled = mv.cancelling;
        c.className = 'mvcancel';
        box.appendChild(c);
      }
      box.appendChild(el('p', 'hint', 'No images can be made until it is done.'));
      return;
    }
    if (!mv.mine && m.state !== 'failed') return;
    var s = moveSummary(m), line = null;
    if (m.state === 'done') {
      line = el('div', 'cpline', 'Moved to ' + to + ': ' + s + (m.bytes_total ? ', ' + bytes(m.bytes_total) : '') +
        (m.seconds ? ' in ' + spanText(m.seconds) : '') + '.');
    } else if (m.state === 'cancelled') {
      line = el('div', 'cpline', 'The move to ' + to + ' was cancelled. Everything is where it was. Complete copies stay on ' + to + ' and are skipped next time.');
    } else if (m.state === 'failed') {
      line = el('div', 'cpline bad', 'The move to ' + to + ' failed' + (m.error ? ': ' + m.error : '.') +
        ' Everything is where it was.' +
        (Number(m.files_done) > 0 ? ' Complete copies stay on ' + to + ' and are skipped next time.' : ''));
    }
    if (line) box.appendChild(line);
    if (m.warning) box.appendChild(el('p', 'hint bad', m.warning));
  }

  // On the Models tab: a short note while the models move.
  function drawMoveBanner() {
    var m = mv.data, on = moveOn() && moveRunning(m);
    show('mvbanner', on);
    if (!on) return;
    var t = Number(m.bytes_total) || 0, d = Number(m.bytes_done) || 0;
    text($('mvbtext'), 'Models are being moved to ' + driveShort(m.to) + (m.state === 'copying' ? ': ' + bytes(d) + ' of ' + bytes(t)
      : m.state === 'deleting' ? ': deleting the old copies' : ': getting ready'));
    $('mvbfill').style.width = (m.state === 'copying' ? movePct(m) : m.state === 'deleting' ? 100 : 0) + '%';
  }
