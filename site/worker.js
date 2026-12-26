// raidtool-web worker: hosts the emscripten raid_engine module off the UI
// thread, mirroring raidtool.exe's background job model. The page posts
// {type:'run', id, cmd, path, a, b, bytes} ; we write the bytes into MEMFS,
// invoke raid_cmd, and stream captured stdout back as {type:'line'} chunks
// followed by {type:'done'}.
importScripts('wasm/raid_engine.js');

let pending = [];
let flushTimer = 0;

function flush() {
    if (!pending.length) return;
    const lines = pending;
    pending = [];
    self.postMessage({ type: 'chunk', lines });
}

Module({
    locateFile: (p) => 'wasm/' + p,
    print: (t) => {
        pending.push(String(t));
        if (pending.length >= 200) flush();
    },
    printErr: (t) => pending.push('[err] ' + String(t)),
    onRuntimeInitialized: () => {
        flush();
        self.postMessage({ type: 'ready' });
    },
}).then((m) => {
    const raidCmd = m.cwrap('raid_cmd', 'number', ['string', 'string', 'string', 'string']);

    self.onmessage = (ev) => {
        const msg = ev.data;
        if (msg.type !== 'run') return;
        try {
            const path = '/' + msg.path;
            m.FS.writeFile(path, new Uint8Array(msg.bytes));
            const t0 = Date.now();
            const rc = raidCmd(msg.cmd, path, msg.a || '', msg.b || '');
            flush();
            self.postMessage({ type: 'done', id: msg.id, rc, ms: Date.now() - t0 });
        } catch (e) {
            flush();
            self.postMessage({ type: 'done', id: msg.id, rc: -1, ms: 0, error: String(e) });
        }
    };
});
