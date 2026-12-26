import wasmtime, sys, os, time

WASM = os.path.join(os.path.dirname(__file__), 'wasm', 'raid_engine.wasm')
RAID = sys.argv[1] if len(sys.argv) > 1 else r'C:\Users\YalishannaZhou\Downloads\R-Slice-Main\assets\songs\watermelon\watermelon.raid'
CMDS = sys.argv[2:] or ['info']

I32 = wasmtime.ValType.i32()
I64T = wasmtime.ValType.i64()

engine = wasmtime.Engine()
store = wasmtime.Store(engine)
mod = wasmtime.Module(engine, open(WASM, 'rb').read())

files = {}
next_fd = [3]
out_buf = bytearray()

def read_mem(addr, n):
    return bytes(instance.exports(store)['memory'].read(store, addr, addr + n))

def write_mem(addr, data):
    instance.exports(store)['memory'].write(store, data, addr)

def read_cstr(addr):
    out = bytearray()
    while True:
        b = read_mem(addr, 1)
        if not b or b == b'\x00': break
        out += b; addr += 1
    return out.decode('utf-8', 'replace')

def host_fd_write(fd, iovs, iovs_len, nwritten):
    print(f'[host] fd_write fd={fd} iovs={iovs_len}', file=sys.stderr, flush=True)
    total = 0
    for i in range(iovs_len):
        ptr = int.from_bytes(read_mem(iovs + i*8, 4), 'little')
        ln  = int.from_bytes(read_mem(iovs + i*8 + 4, 4), 'little')
        print(f'  iov{i}: ptr={ptr} len={ln}', file=sys.stderr, flush=True)
        out_buf.extend(read_mem(ptr, ln)); total += ln
    if len(out_buf) > 200:
        sys.stdout.write(out_buf.decode('utf-8','replace')); sys.stdout.flush(); out_buf.clear()
    write_mem(nwritten, total.to_bytes(4, 'little'))
    return 0

def host_fd_read(fd, iovs, iovs_len, nread):
    print(f'[host] fd_read fd={fd} n={iovs_len}', file=sys.stderr, flush=True)
    f = files.get(fd); total = 0
    if f:
        for i in range(iovs_len):
            ptr = int.from_bytes(read_mem(iovs + i*8, 4), 'little')
            ln  = int.from_bytes(read_mem(iovs + i*8 + 4, 4), 'little')
            chunk = f['data'][f['pos']:f['pos']+ln]
            write_mem(ptr, chunk)
            f['pos'] += len(chunk); total += len(chunk)
    write_mem(nread, total.to_bytes(4, 'little'))
    return 0

def host_openat(a, path_ptr, flags, mode):
    print(f'[host] openat path_ptr={path_ptr}', file=sys.stderr, flush=True)
    path = read_cstr(path_ptr)
    real = RAID if path.endswith('.raid') or os.path.basename(path) == os.path.basename(RAID) else path
    if not os.path.exists(real):
        return -2
    with open(real, 'rb') as fh:
        data = fh.read()
    fd = next_fd[0]; next_fd[0] += 1
    files[fd] = {'data': data, 'pos': 0}
    return fd

def host_fd_seek(fd, off, whence, newoff):
    f = files.get(fd)
    if not f: return -8
    base = {0: 0, 1: f['pos'], 2: len(f['data'])}[whence]
    f['pos'] = max(0, base + off)
    write_mem(newoff, f['pos'].to_bytes(8, 'little'))
    return 0

def host_environ_sizes_get(a, b):
    write_mem(a, (0).to_bytes(4,'little')); write_mem(b, (0).to_bytes(4,'little'))
    return 0

def host_environ_get(a, b): return 0
def host_fd_close(fd): files.pop(fd, None); return 0
def host_ioctl(fd, req, arg): return -25
def host_fcntl64(fd, cmd, arg): return 0
def host_resize(size):
    m = instance.exports(store)['memory']
    try:
        m.grow(store, (size + 65535)//65536)
        return 1
    except Exception:
        return 0
def host_abort(): raise RuntimeError('abort')
def host_cxa(a, b, c): raise RuntimeError('cxa_throw')
def host_assert(a, b, c, d): raise RuntimeError('assert')
def host_clock(id_, prec, tptr):
    write_mem(tptr, time.monotonic_ns().to_bytes(8, 'little'))
    return 0

def F(params, fn):
    return wasmtime.Func(store, wasmtime.FuncType([store, I32]*(0) or [wasmtime.ValType(t) for t in params], [wasmtime.ValType.I32]), fn)

# build FuncTypes explicitly
def mk(params, results=[I32]):
    ft = wasmtime.FuncType([p for p in params], [r for r in results])
    return wasmtime.Func(store, ft, fn_holder[0]) if False else None

linker = wasmtime.Linker(engine)
def define(mod_name, name, params, results, pyfn):
    ft = wasmtime.FuncType([p for p in params], [r for r in results])
    func = wasmtime.Func(store, ft, pyfn)
    linker.define(store, mod_name, name, func)


define('env', '__cxa_throw', [I32,I32,I32], [], host_cxa)
define('env', '__assert_fail', [I32,I32,I32,I32], [], host_assert)
define('env', '__syscall_openat', [I32,I32,I32,I32], [I32], host_openat)
define('env', '__syscall_fcntl64', [I32,I32,I32], [I32], host_fcntl64)
define('env', '__syscall_ioctl', [I32,I32,I32], [I32], host_ioctl)
define('env', '_abort_js', [], [], host_abort)
define('env', 'emscripten_resize_heap', [I32], [I32], host_resize)
define('wasi_snapshot_preview1', 'fd_write', [I32,I32,I32,I32], [I32], host_fd_write)
define('wasi_snapshot_preview1', 'fd_read', [I32,I32,I32,I32], [I32], host_fd_read)
define('wasi_snapshot_preview1', 'fd_close', [I32], [I32], host_fd_close)
define('wasi_snapshot_preview1', 'environ_sizes_get', [I32,I32], [I32], host_environ_sizes_get)
define('wasi_snapshot_preview1', 'environ_get', [I32,I32], [I32], host_environ_get)
define('wasi_snapshot_preview1', 'fd_seek', [I32,I64T,I32,I32], [I32], host_fd_seek)
define('wasi_snapshot_preview1', 'clock_time_get', [I32,I64T,I32], [I32], host_clock)

instance = linker.instantiate(store, mod)
ex = instance.exports(store)
ex['__wasm_call_ctors'](store)

malloc = ex['malloc']; free = ex['free']; cmd_fn = ex['raid_cmd']

def cstr(s):
    b = s.encode() + b'\x00'
    p = malloc(store, len(b))
    write_mem(p, b)
    return p

for c in CMDS:
    if c == 'window':
        args = [c, RAID, '0', '10']
    elif c == 'patterns':
        args = [c, RAID, '', '']
    else:
        args = [c, RAID, '', '']
    ptrs = [cstr(s) for s in args]
    out_buf.clear()
    t0 = time.time()
    print(f'[py] calling raid_cmd {args}', file=sys.stderr, flush=True)
    rc = cmd_fn(store, *ptrs)
    print(f'[py] raid_cmd returned {rc}', file=sys.stderr, flush=True)
    dt = time.time() - t0
    for p in ptrs: free(store, p)
    text = out_buf.decode('utf-8', 'replace')
    print(f'===== {c} (rc={rc}, {dt*1000:.0f}ms, {len(text)} bytes) =====')
    print(text[:6000])
    sys.stdout.flush()
    if len(text) > 6000: print(f'... [{len(text)-6000} more bytes]')
