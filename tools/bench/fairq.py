#!/usr/bin/env python3
"""fairq.py - large / abusive REQ catalogue for the fairness work (docs/FAIRNESS.md).

  fairq.py probe PORT WLDIR [names]       each REQ alone on an idle relay: ms to
                                          EOSE (median of 3), events, MB
  fairq.py attack PORT WLDIR NAME [-c conns] [-k inflight] [-s secs] [--noread]
                                          C connections each keep K copies of
                                          REQ NAME in flight for S seconds
                                          (re-sent at EOSE; --noread: send K and
                                          never read: a slow / stalled client)
Output: one key=value line. Pure stdlib + `websockets`. Every REQ is within the
default NIP-11 limits (20 filters, 5000 items, 10000 authors, limit 500)."""
import asyncio, json, os, random, sys, time
import websockets

def catalogue(wl):
    authors = [l.strip() for l in open('/tmp/authors.txt')] if os.path.exists('/tmp/authors.txt') else []
    if not authors:
        seen = {}
        for l in open(os.path.join(wl, 'preload.txt')):
            e = json.loads(l)[1]; seen[e['pubkey']] = seen.get(e['pubkey'], 0) + 1
        authors = sorted(seen, key=seen.get, reverse=True)
        open('/tmp/authors.txt', 'w').write('\n'.join(authors))
    rnd = random.Random(7)
    hexr = lambda: '%064x' % rnd.getrandbits(256)
    top = authors[:5000]
    kinds20 = [1, 7, 7368, 5300, 9735, 4420, 30078, 6, 0, 5, 3, 30023, 10002, 1111, 16, 9802, 1984, 10000, 30311, 31990]
    return {
        # normal-sized references (a home feed and a thread), for scale
        'home':       [{"kinds": [1, 6], "authors": top[:300], "limit": 200}],
        'thread':     [{"#e": [hexr()], "kinds": [1, 7], "limit": 200}],
        # large but within limits
        'wide20':     [{"kinds": [k], "limit": 500} for k in kinds20],        # up to 10000 events
        'empty20':    [{"until": 1795992392 - i * 3600, "limit": 500} for i in range(20)],
        'authors5k':  [{"authors": top, "limit": 500}],                       # top-k, no kinds
        'authors5kk': [{"authors": top, "kinds": [1, 6, 7], "limit": 500}],   # merge, 15000 probes
        'authors20x': [{"authors": top[i * 250:(i + 1) * 250], "kinds": [1], "limit": 500} for i in range(20)],
        'deep':       [{"kinds": [1], "until": 1795827785 + 3600, "limit": 500}],
        'nolimit':    [{"kinds": [1]}],
        'ids5k':      [{"ids": [hexr() for _ in range(5000)]}],
        'p5k':        [{"#p": top}],                                           # memidx
        'tagmiss':    [{"#r": [hexr()]}],                                       # letter not in memidx
        'tagmiss20':  [{"#r": [hexr()], "kinds": [k]} for k in kinds20],
        'search':     [{"search": "the", "limit": 500}],
        'search20':   [{"search": w, "limit": 500} for w in "the a to and of is in it you that for on this with be have are not but so".split()],
        'count':      'COUNT',
    }

def req_msg(name, q, sid):
    if q == 'COUNT': return json.dumps(["COUNT", sid, {}])
    return json.dumps(["REQ", sid] + q)

async def one(ws, name, q, sid):
    t0 = time.perf_counter(); n = b = 0
    await ws.send(req_msg(name, q, sid))
    while True:
        m = await ws.recv(); b += len(m)
        if m.startswith('["EVENT"'): n += 1; continue
        if m.startswith('["EOSE"') or m.startswith('["COUNT"') or m.startswith('["CLOSED"'):
            if m.startswith('["CLOSED"'): n = -1
            break
    if q != 'COUNT' and n >= 0: await ws.send(json.dumps(["CLOSE", sid]))
    return (time.perf_counter() - t0) * 1e3, n, b

async def probe(port, wl, names):
    cat = catalogue(wl)
    async with websockets.connect(f"ws://127.0.0.1:{port}", max_size=None, ping_interval=None) as ws:
        for name in names or cat:
            rs = [await one(ws, name, cat[name], f"p{i}") for i in range(3)]
            ms = sorted(r[0] for r in rs)[1]
            print(f"{name:11s} ms={ms:8.1f} events={rs[-1][1]:6d} MB={rs[-1][2] / 1e6:6.2f}", flush=True)

async def attack(port, wl, name, conns, k, secs, noread):
    q = catalogue(wl)[name]; done = 0; lat = []; stop = time.time() + secs
    async def conn(ci):
        nonlocal done
        async with websockets.connect(f"ws://127.0.0.1:{port}", max_size=None, ping_interval=None,
                                      max_queue=None if not noread else 1) as ws:
            if noread:
                for i in range(k): await ws.send(req_msg(name, q, f"n{i}"))
                while time.time() < stop: await asyncio.sleep(0.2)
                return
            async def lane(li):
                nonlocal done
                while time.time() < stop:
                    ms, n, b = await one_lane(ws, li)
                    done += 1; lat.append(ms)
            pending = {}
            async def reader():
                while time.time() < stop + 5:
                    try: m = await asyncio.wait_for(ws.recv(), 1)
                    except asyncio.TimeoutError: continue
                    if m.startswith('["EOSE"') or m.startswith('["COUNT"') or m.startswith('["CLOSED"'):
                        sid = json.loads(m)[1]; f = pending.pop(sid, None)
                        if f: f.set_result(None)
            async def one_lane(ws, li):
                sid = f"a{li}"; t0 = time.perf_counter(); fut = asyncio.get_running_loop().create_future()
                pending[sid] = fut; await ws.send(req_msg(name, q, sid)); await fut
                if q != 'COUNT': await ws.send(json.dumps(["CLOSE", sid]))
                return (time.perf_counter() - t0) * 1e3, 0, 0
            rt = asyncio.create_task(reader())
            await asyncio.gather(*(lane(i) for i in range(k)))
            rt.cancel()
    await asyncio.gather(*(conn(i) for i in range(conns)), return_exceptions=True)
    lat.sort()
    p = lambda f: lat[min(len(lat) - 1, int(f * len(lat)))] if lat else 0
    print(f"attack={name} conns={conns} k={k} noread={int(noread)} done={done} per_s={done / secs:.1f} ms_p50={p(.5):.0f} p99={p(.99):.0f}", flush=True)

if __name__ == '__main__':
    a = sys.argv[1:]
    if a[0] == 'probe': asyncio.run(probe(int(a[1]), a[2], a[3:]))
    else:
        opt = lambda f, d: int(a[a.index(f) + 1]) if f in a else d
        asyncio.run(attack(int(a[1]), a[2], a[3], opt('-c', 1), opt('-k', 1), opt('-s', 10), '--noread' in a))
