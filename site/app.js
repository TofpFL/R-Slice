// raidtool-web: raidtool.exe front-end backed by the WASM raid_engine.
// Commands mirror the desktop tool where the engine supports them:
//   verify info meta window patterns stacksums
const ACTIONS = [
    { cmd: 'verify',    label: 'VERIFY',    sub: 'decode check',     color: '#78c8ff' },
    { cmd: 'info',      label: 'INFO',      sub: 'header stats',     color: '#8caaff' },
    { cmd: 'meta',      label: 'META',      sub: 'dump metadata',    color: '#dc8cff' },
    { cmd: 'stacksums', label: 'STACKSUMS', sub: 'note totals',      color: '#7dffb0' },
    { cmd: 'window',    label: 'WINDOW',    sub: 'extract range',    color: '#8cffc8' },
    { cmd: 'patterns',  label: 'PATTERNS',  sub: 'op-stream log',    color: '#ffaa78' },
];

const $ = (id) => document.getElementById(id);
const logEl = $('log'), statusEl = $('status'), engineEl = $('engineState');
const fileInput = $('fileInput'), fileNameEl = $('fileName'), argsEl = $('args');
const dropZone = $('dropZone');

let files = [];
let worker = null;
let workerReady = false;
let running = false;
let runSeq = 0;
const pendingRuns = new Map();
let logLines = [];
let autoscroll = true;

function setStatus(cls, text) { statusEl.className = cls; statusEl.textContent = text; }

const MAX_LOG_LINES = 200000;
const MAX_LOG_NODES = 4000;

function log(text) {
    const s = String(text);
    const lines = s.split('\n');
    for (const ln of lines) {
        if (ln === '') continue;
        logLines.push(ln);
    }
    if (logLines.length > MAX_LOG_LINES)
        logLines = logLines.slice(logLines.length - MAX_LOG_LINES);
    // one text node per chunk keeps the DOM small even for multi-Mline dumps
    logEl.appendChild(document.createTextNode(s.endsWith('\n') ? s : s + '\n'));
    while (logEl.childNodes.length > MAX_LOG_NODES)
        logEl.removeChild(logEl.firstChild);
    if (autoscroll) logEl.scrollTop = logEl.scrollHeight;
}

logEl.addEventListener('scroll', () => {
    autoscroll = logEl.scrollHeight - logEl.scrollTop - logEl.clientHeight < 30;
});

function startWorker() {
    worker = new Worker('worker.js');
    worker.onmessage = (ev) => {
        const m = ev.data;
        if (m.type === 'ready') {
            workerReady = true;
            engineEl.textContent = 'engine: ready';
        } else if (m.type === 'chunk') {
            log(m.lines.join('\n'));
        } else if (m.type === 'done') {
            const pr = pendingRuns.get(m.id);
            pendingRuns.delete(m.id);
            if (m.error) log('[wasm] ' + m.error);
            log(`[done] rc=${m.rc} ${m.ms}ms`);
            if (pr) pr.resolve(m);
        }
    };
    worker.onerror = (e) => {
        engineEl.textContent = 'engine: failed to load';
        log('[worker] ' + (e.message || 'error'));
    };
}

function runOne(file, idx, cmd, a, b) {
    return new Promise(async (resolve) => {
        const id = ++runSeq;
        pendingRuns.set(id, { resolve });
        const name = `in_${idx}_${file.name.replace(/[^\w.\-]+/g, '_')}`;
        const buf = await file.arrayBuffer();
        worker.postMessage({ type: 'run', id, cmd, path: name, a, b, bytes: buf }, [buf]);
    });
}

async function runAction(act) {
    if (running) { log('[tool] busy - wait for the current job'); return; }
    if (!files.length) { log('[tool] choose a .raid file first'); return; }
    const parts = argsEl.value.trim().split(/\s+/).filter(Boolean);
    let a = '', b = '';
    if (act.cmd === 'window') {
        if (parts.length < 2) { log('[tool] window needs EXTRA ARGS like: 0 30000'); return; }
        a = parts[0]; b = parts[1];
    } else if (act.cmd === 'patterns' && parts.length) {
        a = parts[0]; if (parts[1]) b = parts[1];
    }
    running = true;
    setStatus('busy', 'RUNNING');
    document.querySelectorAll('.act').forEach((b) => b.disabled = true);
    try {
        for (let i = 0; i < files.length; ++i) {
            const f = files[i];
            log(`[tool] ${act.label}: ${f.name}`);
            await runOne(f, i, act.cmd, a, b);
        }
        setStatus('idle', 'IDLE');
        log('[tool] finished.');
    } catch (e) {
        setStatus('err', 'FAILED');
        log('[tool] error: ' + e);
    } finally {
        running = false;
        document.querySelectorAll('.act').forEach((b) => b.disabled = false);
    }
}

// ---- UI wiring ----
const grid = $('actions');
for (const a of ACTIONS) {
    const b = document.createElement('button');
    b.className = 'act';
    b.style.borderColor = a.color;
    b.innerHTML = `${a.label}<small>${a.sub}</small>`;
    b.onclick = () => runAction(a);
    grid.appendChild(b);
}

function setFiles(list) {
    files = Array.from(list).filter((f) => /\.raid$/i.test(f.name));
    fileNameEl.textContent = files.length
        ? files.map((f) => `${f.name} (${(f.size / 1048576).toFixed(1)} MB)`).join(', ')
        : 'no .raid file selected';
    dropZone.classList.toggle('hidden', files.length > 0);
}

$('browse').onclick = () => fileInput.click();
fileInput.onchange = () => setFiles(fileInput.files);

['dragover', 'dragenter'].forEach((t) =>
    document.body.addEventListener(t, (e) => { e.preventDefault(); dropZone.classList.add('over'); }));
['dragleave', 'drop'].forEach((t) =>
    document.body.addEventListener(t, (e) => { e.preventDefault(); dropZone.classList.remove('over'); }));
document.body.addEventListener('drop', (e) => {
    if (e.dataTransfer.files.length) {
        setFiles(e.dataTransfer.files);
        log(`[tool] ${files.length} file(s) loaded`);
    }
});

$('saveLog').onclick = () => {
    const blob = new Blob([logLines.join('\n') + '\n'], { type: 'text/plain' });
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = 'raidtool_log.txt';
    a.click();
    URL.revokeObjectURL(a.href);
};

startWorker();
