// The driver against the stock firmware, in pmb887x-emu: what the phone boots on, lists and reads
// of what the driver wrote, with and without cuts of power, and what the driver reads of what the
// phone wrote, with cuts in the phone's own writes. See README.md here.
//
//   cd $NODE_SIE_FFS && npx tsx /path/to/sieffs/tests/stock/stock.mts SUITE [PHONE]
//
// SUITE: driver-cuts, phone-cuts, roundtrip, order, all. PHONE: el71 (default) or s75.
import { spawnSync } from "node:child_process";
import * as crypto from "node:crypto";
import * as fs from "node:fs";
import * as os from "node:os";
import * as path from "node:path";
import { pathToFileURL } from "node:url";

const SIEFFS = path.resolve(path.dirname(new URL(import.meta.url).pathname), "../..");
const NSF = process.env.NODE_SIE_FFS ?? "/workspace/node-sie-ffs";
const FULLFLASHES = process.env.SIEFFS_STOCK_FULLFLASHES ?? "/workspace/fullflashes";
const TOOL = path.join(SIEFFS, "build/sieffsimg");
const WORK = process.env.SIEFFS_STOCK_WORK ?? fs.mkdtempSync(path.join(os.tmpdir(), "sieffs-stock-"));

const phoneTs = await import(pathToFileURL(path.join(NSF, "tests/e2e/phone.ts")).href);
const phonesTs = await import(pathToFileURL(path.join(NSF, "tests/e2e/phones.ts")).href);

// A phone's FFS_0, the volume /Data is, as the driver mounts it (F11 for the ids, W4 for the order)
interface Volume { phone: any; file: string; args: string[]; env: Record<string, string>; }
const VOLUMES: Record<string, Volume> = {
    el71: { phone: phonesTs.EL71, file: "EL71v41lg91.bin", args: ["0x2840000", "0x40000", "71", "ELKA", "FFS_0", "2048"],
            env: { SIEFFSIMG_ID_LIMIT: "0xC400" } },
    s75:  { phone: phonesTs.S75, file: "S75v40lg1.bin", args: ["0x1C00000", "0x20000", "222", "SGOLD2", "FFS_0", "2048"],
            env: { SIEFFSIMG_ID_LIMIT: "0xFFFA", SIEFFSIMG_SCAN_FIRST: "32" } },
};

type View = Map<string, string>;

// At most JOBS emulators at once: boot() takes a slot, endSession() and cutPower() give it back
const JOBS = Number(process.env.SIEFFS_STOCK_JOBS ?? 16);
let slots = JOBS;
const waiting: (() => void)[] = [];
async function acquire(): Promise<void> {
    if (slots > 0) {
        slots--;
        return;
    }
    await new Promise<void>((r) => waiting.push(r));
}
function release(): void {
    const next = waiting.shift();
    if (next) {
        next();
    } else {
        slots++;
    }
}

async function endSession(session: any): Promise<void> {
    try {
        await phoneTs.shutdown(session);
    } finally {
        release();
    }
}

// Emulators started a few seconds apart: a crowd of QEMUs starting at once misses the harness's
// 60 s for QEMU to start.
let nextStart = 0;
async function staggered(): Promise<void> {
    const now = Date.now(), at = Math.max(now, nextStart);
    nextStart = at + 3000;
    await new Promise((r) => setTimeout(r, at - now));
}

let failures = 0, checks = 0;
function check(ok: boolean, what: string): boolean {
    checks++;
    if (!ok) {
        failures++;
        console.log(`FAIL ${what}`);
    }
    return ok;
}

function fnv(data: Uint8Array, h = 2166136261): number {
    for (const b of data) {
        h = Math.imul(h ^ b, 16777619) >>> 0;
    }
    return h;
}

function bytes(seed: string, n: number): Buffer {
    const out = Buffer.alloc(n);
    let block = Buffer.alloc(0);
    for (let i = 0, k = 0; i < n; i++) {
        if (i % 32 === 0) {
            block = crypto.createHash("sha256").update(`${seed}:${k++}`).digest();
        }
        out[i] = block[i % 32];
    }
    return out;
}

function tool(v: Volume, image: string, cmd: string[], env: Record<string, string> = {}): { status: number, out: string, err: string } {
    const r = spawnSync(TOOL, [image, ...v.args, ...cmd], { env: { ...process.env, ...v.env, ...env }, encoding: "utf8" });
    return { status: r.status ?? -1, out: r.stdout, err: r.stderr };
}

function must(r: { status: number, err: string }, what: string): void {
    if (r.status !== 0) {
        throw new Error(`${what}: ${r.err.trim()}`);
    }
}

function local(name: string, data: Buffer): string {
    const file = path.join(WORK, name);
    fs.writeFileSync(file, data);
    return file;
}

// What the driver reads under dir, without writing anything
function driverView(v: Volume, image: string, dir: string): View {
    const view: View = new Map();
    for (const line of tool(v, image, ["hash", dir], { SIEFFSIMG_RO: "1" }).out.split("\n")) {
        const [p, size, hash, err] = line.split("\t");
        if (p) {
            view.set(p, size === "ERROR" || err ? "ERROR" : `${size} ${hash}`);
        }
    }
    return view;
}

// The largest file fetched over OBEX: the emulated phones' serial link drops a transfer of a MiB
// or two. A larger file is checked by the size the phone lists.
const GET_MAX = 65536;
function listedOnly(view: View): View {
    return new Map([...view].map(([p, s]) => {
        const size = Number(s.split(" ")[0]);
        return [p, size > GET_MAX ? `${size} listed` : s];
    }));
}

// What the phone lists and reads under dir (/Data is the volume's root)
async function phoneView(session: any, dir: string): Promise<View> {
    const view: View = new Map();
    const walk = async (d: string) => {
        for (const e of await session.obex.readDir(`/Data${d}`)) {
            const p = `${d}/${e.name}`;
            if (process.env.SIEFFS_STOCK_VERBOSE) {
                console.log(`  ${new Date().toISOString().slice(11, 19)} ${p} ${e.size}`);
            }
            if (e.isDir) {
                await walk(p);
            } else if (e.size > GET_MAX) {
                view.set(p, `${e.size} listed`);
            } else {
                try {
                    const data = await session.obex.getFile(`/Data${p}`);
                    view.set(p, `${data.length} ${fnv(data).toString(16).padStart(8, "0")}`);
                } catch {
                    view.set(p, "ERROR");
                }
            }
        }
    };
    await walk(dir);
    return view;
}

function show(view: View): string {
    return [...view].map(([p, s]) => `${p}=${s}`).join(", ") || "(nothing)";
}

function same(a: View, b: View): boolean {
    return a.size === b.size && [...a].every(([p, s]) => b.get(p) === s);
}

// Boots the phone on image; a panic in l1bbcsg, which the EL71 has in a third of its boots in the
// emulator before anything is sent to it, is booted again on the image as it was.
async function boot(v: Volume, image: string): Promise<{ session?: any, panic?: string }> {
    await acquire();
    await staggered();
    const r = await bootHeld(v, image);
    if (!r.session) {
        release();
    }
    return r;
}

async function bootHeld(v: Volume, image: string): Promise<{ session?: any, panic?: string }> {
    const original = fs.readFileSync(image);
    for (let attempt = 1; attempt <= 4; attempt++) {
        try {
            return { session: await phoneTs.boot(v.phone, image) };
        } catch (e) {
            const message = (e as Error).message;
            const panic = message.match(/>>EXIT<<[^|\n]*/)?.[0] ?? message.split("\n")[0];
            if (!/l1bbcsg/.test(message) || attempt === 4) {
                return { panic };
            }
            fs.writeFileSync(image, original);
            await staggered();
        }
    }
    return { panic: "no boot" };
}

// Stops the emulator as a cut of power would: QEMU, on SIGTERM, stops the CPU and completes the
// flash writes it was given before it exits, so the fullflash holds every write up to that point.
async function cutPower(session: any, image: string): Promise<void> {
    const pids = spawnSync("pgrep", ["-f", `--fullflash ${image}`], { encoding: "utf8" }).stdout.split("\n").filter(Boolean);
    for (const pid of pids) {
        try { process.kill(Number(pid), "SIGTERM"); } catch { /* gone */ }
    }
    for (let i = 0; i < 300 && spawnSync("pgrep", ["-f", `--fullflash ${image}`]).status === 0; i++) {
        await new Promise((r) => setTimeout(r, 100));
    }
    try {
        await session.obex.disconnect().catch(() => {});
        await session.emulated.port.close().catch(() => {});
        await session.emulated.stop();
    } finally {
        release();
    }
}

function fresh(v: Volume, name: string): string {
    const dir = path.join(WORK, v.phone.device, name);
    fs.mkdirSync(dir, { recursive: true });
    const image = path.join(dir, v.file);
    fs.copyFileSync(path.join(FULLFLASHES, v.file), image);
    for (const f of fs.readdirSync(FULLFLASHES).filter((f) => f.startsWith(v.file) && f !== v.file)) {
        fs.copyFileSync(path.join(FULLFLASHES, f), path.join(dir, f));
    }
    return image;
}

// ---------------------------------------------------------------- the driver's cuts, then the phone

// /t as every case starts from: files of one piece, of several, and rewritten ones, whose old
// records are deleted, for a reclaim to have something to do
function setup(v: Volume, image: string): Map<string, Buffer> {
    const files = new Map<string, Buffer>([["/t/a", bytes("a", 5000)], ["/t/b", bytes("b", 300)], ["/t/c", bytes("c", 30000)]]);
    must(tool(v, image, ["mkdir", "/t"]), "mkdir /t");
    for (const [p, data] of files) {
        must(tool(v, image, ["put", p, local("in", data)]), `put ${p}`);
    }
    for (let i = 0; i < 3; i++) {
        must(tool(v, image, ["put", "/t/a", local("in", files.get("/t/a")!)]), "rewrite /t/a");
    }
    return files;
}

const DRIVER_OPS: Record<string, (v: Volume) => string[]> = {
    new:     () => ["put", "/t/n", local("n", bytes("n", 30000))],
    rewrite: () => ["put", "/t/a", local("a2", bytes("a2", 7000))],
    rm:      () => ["rm", "/t/c"],
    mv:      () => ["mv", "/t/b", "/t/b2"],
    mvdir:   () => ["mv", "/t/c", "/c"],
    gc:      () => ["gc"],
};

async function driverCuts(v: Volume): Promise<void> {
    const base = fresh(v, "driver-base");
    setup(v, base);
    const baseData = fs.readFileSync(base);
    const cases: Promise<void>[] = [];
    for (const [op, args] of Object.entries(DRIVER_OPS)) {
        const probe = fresh(v, `driver-${op}-probe`);
        fs.writeFileSync(probe, baseData);
        const total = Number(tool(v, probe, args(v), { SIEFFSIMG_CUT: "100000000" }).err.match(/(\d+) flash operations/)?.[1] ?? 0);
        const points = [...new Set([1, 2, 3, Math.floor(total / 3), Math.floor(total * 2 / 3), total - 2, total - 1])]
            .filter((j) => j > 0 && j < total);
        console.log(`${op}: ${total} flash operations; cuts after ${points.join(", ")}`);
        for (const j of points) {
            const cut = fresh(v, `driver-${op}-${j}`);
            fs.writeFileSync(cut, baseData);
            tool(v, cut, args(v), { SIEFFSIMG_CUT: String(j) });
            const asCut = new Map([...driverView(v, cut, "/t"), ...driverView(v, cut, "/c")]);
            // The phone first: its boot repairs what the cut left, and the driver then reads the same
            const phoneFirst = fresh(v, `driver-${op}-${j}-phone`);
            fs.copyFileSync(cut, phoneFirst);
            cases.push(phoneCase(v, phoneFirst, `${v.phone.device} ${op} cut after ${j}, the phone first`, asCut, true));
            // The driver first: its mount repairs, and it writes a file
            must(tool(v, cut, ["put", "/t/after", local("after", bytes("after", 100))]), "put /t/after");
            const written = new Map([...driverView(v, cut, "/t"), ...driverView(v, cut, "/c")]);
            check(written.get("/t/after") === `100 ${fnv(bytes("after", 100)).toString(16).padStart(8, "0")}`, `${op} cut after ${j}: the driver wrote /t/after`);
            cases.push(phoneCase(v, cut, `${v.phone.device} ${op} cut after ${j}, the driver first`, written, false));
        }
    }
    await Promise.all(cases);
}

// Boots the phone, which must list and read under /t and /c what the driver reads; with phoneFirst,
// the driver must read the same of what the phone's boot left.
async function phoneCase(v: Volume, image: string, what: string, expect: View, phoneFirst: boolean, dirs = ["/t", "/c"]): Promise<void> {
    const { session, panic } = await boot(v, image);
    if (!check(!!session, `${what}: the phone boots (${panic})`)) {
        return;
    }
    let seen: View = new Map();
    try {
        for (const d of dirs) {
            seen = new Map([...seen, ...await phoneView(session, d).catch((e) => d === dirs[0] ? Promise.reject(e) : new Map())]);
        }
    } finally {
        await endSession(session);
    }
    expect = listedOnly(expect);
    const ok = check(same(seen, expect), `${what}: the phone reads ${show(seen)}; the driver ${show(expect)}`);
    if (phoneFirst) {
        const after = listedOnly(new Map(dirs.flatMap((d) => [...driverView(v, image, d)])));
        check(same(after, seen), `${what}: after the phone's boot the driver reads ${show(after)}; the phone ${show(seen)}`);
    }
    if (ok) {
        console.log(`ok ${what}: ${show(seen)}`);
    }
}

// ---------------------------------------------------------------- the phone's cuts, then the driver

const PHONE_OPS: Record<string, (s: any) => Promise<unknown>> = {
    new:     (s) => s.obex.putFile("/Data/t/n", bytes("pn", 40000)),
    rewrite: (s) => s.obex.putFile("/Data/t/a", bytes("pa", 9000)),
    rm:      (s) => s.obex.deleteFile("/Data/t/c"),
    mv:      (s) => s.obex.move("/Data/t/b", "/Data/t/b2"),
};

async function phoneCuts(v: Volume): Promise<void> {
    const base = fresh(v, "phone-base");
    setup(v, base);
    const baseData = fs.readFileSync(base);
    await Promise.all(Object.entries(PHONE_OPS).map(async ([op, run]) => {
        // How long the operation takes, uncut: the cuts are spread over it
        const whole = fresh(v, `phone-${op}-whole`);
        fs.writeFileSync(whole, baseData);
        const { session, panic } = await boot(v, whole);
        if (!check(!!session, `${op}: the phone boots (${panic})`)) {
            return;
        }
        const t0 = Date.now();
        await run(session);
        const took = Date.now() - t0;
        await endSession(session);
        console.log(`${op}: ${took} ms uncut; driver reads ${show(driverView(v, whole, "/t"))}`);
        await Promise.all([0.1, 0.25, 0.4, 0.55, 0.7, 0.85, 0.95, 1.0].map(async (frac) => {
            const delay = Math.round(took * frac);
            const what = `${v.phone.device} ${op} cut by the phone after ${delay} ms`;
            const image = fresh(v, `phone-${op}-${delay}`);
            fs.writeFileSync(image, baseData);
            const b = await boot(v, image);
            if (!check(!!b.session, `${what}: the phone boots before (${b.panic})`)) {
                return;
            }
            run(b.session).catch(() => {});
            await new Promise((r) => setTimeout(r, delay));
            await cutPower(b.session, image);
            const asCut = driverView(v, image, "/t");
            await phoneCase(v, image, what, asCut, true);
        }));
    }));
}

// ---------------------------------------------------------------- large files and directories

async function roundtrip(v: Volume): Promise<void> {
    // The driver writes, the phone reads
    const image = fresh(v, "roundtrip");
    const driverFirst = !process.env.SIEFFS_STOCK_RT_PHONE_ONLY;
    if (driverFirst) {
    must(tool(v, image, ["mkdir", "/t"]), "mkdir /t");
    must(tool(v, image, ["put", "/t/big", local("big", bytes("big", 2 * 1024 * 1024 + 123))]), "put /t/big");
    must(tool(v, image, ["mkdir", "/t/many"]), "mkdir /t/many");
    for (let i = 0; i < 120; i++) {
        must(tool(v, image, ["put", `/t/many/f${i}`, local("in", bytes(`m${i}`, 1 + (i * 97) % 3000))]), `put /t/many/f${i}`);
    }
    for (let i = 0; i < 120; i += 3) {
        must(tool(v, image, ["rm", `/t/many/f${i}`]), `rm /t/many/f${i}`);
    }
    await phoneCase(v, image, "the driver's 2 MiB file and 80 files of a directory", driverView(v, image, "/t"), false);
    }

    // The phone writes about a quarter MiB, the driver reads; again after the phone's next boot, which
    // reclaims. The emulated phones' OBEX link stalls after a few hundred KiB in one session, on
    // a stock image too, or after some forty small files, so the writes go in sessions of at most
    // 100 KiB, each operation counted as 3 KiB more.
    type Op = { kind: "mkdir" | "put" | "rm" | "free", p: string, data?: Buffer };
    const ops: Op[] = [{ kind: "mkdir", p: "/r" }];
    for (let k = 0; k < 4; k++) {
        ops.push({ kind: "put", p: `/r/big${k}`, data: bytes(`rbig${k}`, 48 * 1024 + k) });
    }
    for (let i = 0; i < 30; i++) {
        ops.push({ kind: "put", p: `/r/f${i}`, data: bytes(`r${i}`, 1 + (i * 131) % 4000) });
    }
    for (let i = 0; i < 30; i += 3) {
        ops.push({ kind: "rm", p: `/r/f${i}` });
    }
    for (let i = 30; i < 40; i++) {
        ops.push({ kind: "put", p: `/r/f${i}`, data: bytes(`r${i}`, 1 + (i * 131) % 4000) });
    }
    ops.push({ kind: "free", p: "" });
    const sent: View = new Map();
    let free = -1;
    for (let at = 0; at < ops.length;) {
        const { session, panic } = await boot(v, image);
        if (!check(!!session, `the phone boots to write (${panic})`)) {
            return;
        }
        try {
            for (let bytesSent = 0; at < ops.length && (bytesSent === 0 || bytesSent + (ops[at].data?.length ?? 0) + 3 * 1024 <= 100 * 1024); at++) {
                const op = ops[at];
                if (process.env.SIEFFS_STOCK_VERBOSE) {
                    console.log(`  ${new Date().toISOString().slice(11, 19)} ${op.kind} ${op.p} ${op.data?.length ?? ""}`);
                }
                if (op.kind === "mkdir") {
                    await session.obex.mkdir(`/Data${op.p}`);
                } else if (op.kind === "put") {
                    await session.obex.putFile(`/Data${op.p}`, op.data!);
                    sent.set(op.p, `${op.data!.length} ${fnv(op.data!).toString(16).padStart(8, "0")}`);
                    bytesSent += op.data!.length;
                } else if (op.kind === "rm") {
                    await session.obex.deleteFile(`/Data${op.p}`);
                    sent.delete(op.p);
                } else {
                    free = await session.obex.getAvailable();
                }
                bytesSent += 3 * 1024;
            }
        } finally {
            await endSession(session);
        }
    }
    // The free space the phone tells after its own writes is the driver's (F13)
    const info = tool(v, image, ["obex-info"], { SIEFFSIMG_RO: "1" }).out.match(/free (\d+)/)?.[1];
    check(String(free) === info, `the free space after the phone's writes: the phone ${free}, the driver ${info}`);
    check(same(driverView(v, image, "/r"), sent), `the phone's files: the driver reads ${show(driverView(v, image, "/r"))}`);
    const again = await boot(v, image);
    if (check(!!again.session, `the phone boots again (${again.panic})`)) {
        await endSession(again.session);
        check(same(driverView(v, image, "/r"), sent), "the phone's files after its next boot");
    }
    // The driver writes into the phone's directory, the phone reads
    must(tool(v, image, ["put", "/r/d", local("d", bytes("d", 50000))]), "put /r/d");
    must(tool(v, image, ["rm", "/r/f1"]), "rm /r/f1");
    await phoneCase(v, image, "the driver's changes to the phone's directory", driverView(v, image, "/r"), false, ["/r"]);
}

// ---------------------------------------------------------------- the order of the mount's scan

// A valid record is copied, byte for byte, into a block the phone's table lists before or after
// the original's: of two records of one id the mount keeps the one it finds first and deletes the
// other (W4). Which one the phone deleted tells its order.
async function order(v: Volume, key: string): Promise<void> {
    const image = fresh(v, "order");
    const data = fs.readFileSync(image);
    const [off, bs, nb] = v.args.slice(0, 3).map((x) => Number(x));
    const elka = v.args[3] === "ELKA";
    const unit = elka ? 32 : 16;
    const top = elka ? bs - 64 : bs - 16;
    const first = Number(v.env.SIEFFSIMG_SCAN_FIRST ?? 0);
    // A small valid record with its data in the data area, in a block the table lists late
    const blockAt = (k: number) => (first + k) % nb;
    let src: { block: number, fit: number, id: number, size: number, data: number } | undefined;
    let dst: { block: number, fit: number, data: number } | undefined;
    const walk = (bi: number, f: (fit: number, st: number, id: number, size: number, d: number) => boolean | void) => {
        const b = off + bi * bs;
        for (let o = top; o >= unit; ) {
            const st = data.readUInt32LE(b + o), id = data.readUInt32LE(b + o + 4), size = data.readUInt32LE(b + o + 8), d = data.readUInt32LE(b + o + 12);
            if (st === 0xFFFFFFFF || f(o, st, id, size, d)) {
                return o;
            }
            o -= elka && (size <= 0x200 || ((size & 0x1C00) && (size & 0x3FF) && (size & 0x3FF) <= 0x200)) ? 32 * (1 + Math.ceil((size & (size <= 0x200 ? 0xFFF : 0x3FF)) / 16)) : unit;
        }
        return unit - 16;
    };
    const elkaNeed = 0x400;
    // Room for a copy in the block the table lists earliest that has it
    let dstK = -1;
    for (let k = 0; k < nb - 1 && !dst; k++) {
        const bi = blockAt(k), b = off + bi * bs;
        let end = elka ? 0 : 16, last = top + unit;
        const low = walk(bi, (fit, st, id, size, d) => {
            last = fit;
            const e = d + (elka ? Math.ceil(size / 0x400) * 0x400 : size + (size & 1));
            if (size && e <= fit && e > end) { end = e; }
        });
        const next = (low < unit ? last : low);
        if (data.readUInt32LE(b + next) === 0xFFFFFFFF && next - unit > end + (elka ? elkaNeed : 256) + 4 * unit) {
            dst = { block: bi, fit: next, data: elka ? Math.ceil(end / 0x400) * 0x400 : end + (end & 1) };
            dstK = k;
        }
    }
    if (!check(!!dst, "order: room in a block")) {
        return;
    }
    // A small valid record with its data in the data area, in a block the table lists after it
    for (let k = nb - 1; k > dstK && !src; k--) {
        walk(blockAt(k), (fit, st, id, size, d) => {
            if (st === 0xFFFFFFC0 && (elka ? size >= 0x400 && size <= 0x800 && (size & 0x3FF) === 0 : size >= 16 && size <= 200)) {
                src = { block: blockAt(k), fit, id, size, data: d };
                return true;
            }
        });
    }
    if (!check(!!src, "order: a record to copy, listed after the room")) {
        return;
    }
    const need = elka ? elkaNeed : src!.size;
    const s = src!, d = dst!;
    const sb = off + s.block * bs, db = off + d.block * bs;
    data.copy(data, db + d.data, sb + s.data, sb + s.data + need);
    const entry = Buffer.alloc(16);
    entry.writeUInt32LE(0xFFFFFFC0, 0); entry.writeUInt32LE(s.id, 4); entry.writeUInt32LE(s.size, 8); entry.writeUInt32LE(d.data, 12);
    entry.copy(data, db + d.fit);
    fs.writeFileSync(image, data);
    console.log(`order: record ${s.id.toString(16)} copied from block ${s.block} (listed ${(s.block - first + nb) % nb}) to block ${d.block} (listed ${(d.block - first + nb) % nb})`);
    const { session, panic } = await boot(v, image);
    if (!check(!!session, `order: the phone boots (${panic})`)) {
        return;
    }
    await endSession(session);
    // The ELKA firmware reclaims a block with a deleted record at its boot: its erase count goes
    // up, and its entries are gone; the SGOLD2 one leaves the deleted entry where it was.
    const after = fs.readFileSync(image);
    const count = (buf: Buffer, b: number) => buf.readUInt16LE(b + (elka ? bs - 32 : 0) + 8);
    const reclaimedOrig = count(after, sb) !== count(data, sb), reclaimedCopy = count(after, db) !== count(data, db);
    const stOrig = after.readUInt32LE(sb + s.fit), stCopy = after.readUInt32LE(db + d.fit);
    const origDeleted = reclaimedOrig ? !reclaimedCopy : stOrig === 0xFFFFFF00;
    const copyDeleted = reclaimedCopy ? !reclaimedOrig : stCopy === 0xFFFFFF00;
    console.log(`order ${key}: after the boot the original's block ${reclaimedOrig ? "was reclaimed" : `has state ${stOrig.toString(16)}`}, the copy's ${reclaimedCopy ? "was reclaimed" : `has state ${stCopy.toString(16)}`}`);
    check(origDeleted && !copyDeleted, `order ${key}: the phone kept the record of the block its table lists first (scan_first ${first})`);
}

// ----------------------------------------------------------------

// Performance measurements
type Sample = { op: string; n: number; file: string; start: number[]; end: number[] };

function compareIO(v: Volume, dir: string, rows: Sample[]): void {
    const [offset, bs, blocks] = v.args.map(Number);
    const inside = (a: string) => parseInt(a, 16) >= offset && parseInt(a, 16) < offset + bs * blocks;
    const driver = path.join(dir, "driver.bin"), host = path.join(dir, "payload");
    const fd = fs.openSync(path.join(dir, "trace"), "r");
    const csv = ["op,size,stock_read_B,sieffs_read_B,stock_program_B,sieffs_program_B,stock_erases,sieffs_erases"];
    try {
        for (const {op, n, file, start, end} of rows) {
            const buf = Buffer.alloc(end[1] - start[1]);
            if (fs.readSync(fd, buf, 0, buf.length, start[1]) !== buf.length) throw new Error("short trace");
            const trace = buf.toString();
            let programmed = 0, erases = 0;
            for (const m of trace.matchAll(/program (?:single )?word \[(\d+)\]: [\dA-F]+ to ([\dA-F]+)/g)) {
                if (inside(m[2])) programmed += Number(m[1]);
            }
            for (const m of trace.matchAll(/confirm erase block ([\dA-F]+)/g)) {
                if (inside(m[1])) erases++;
            }
            const loads = end[0] - start[0];
            if (op === "read" ? loads < n : programmed < n) throw new Error(`missing stock traffic for ${op} ${file}`);
            const data = bytes(op === "read" ? "r" : op, n);
            if (op !== "read") fs.writeFileSync(host, data);
            const res = tool(v, driver, [op === "read" ? "get" : "put", file, host], { SIEFFSIMG_IO: "1" });
            must(res, file);
            if (op !== "read") must(tool(v, driver, ["get", file, host]), "readback");
            if (!data.equals(fs.readFileSync(host))) throw new Error("driver mismatch " + file);
            const [r, p, e] = res.out.trim().split(" ").map(Number);
            if (!(op === "read" ? r >= n : p >= n)) throw new Error("missing driver traffic " + file);
            csv.push([op, n, loads, r, programmed, p, erases, e].join(","));
        }
    } finally {
        fs.closeSync(fd);
    }
    fs.writeFileSync(path.join(dir, "io.csv"), csv.join("\n") + "\n");
    console.log(csv.join("\n"));
}


async function perf(v: Volume): Promise<void> {
    const image = fresh(v, "perf"), dir = path.dirname(image);
    const [offset, bs, blocks] = v.args.map(Number);
    const lo = 0xa0000000 + offset, hi = lo + bs * blocks;
    const counter = path.join(dir, "loads"), trace = path.join(dir, "trace");
    fs.writeFileSync(counter, Buffer.alloc(8));
    process.env.BENCH_PLUGIN = `${WORK}/loads.so,lo=${lo},hi=${hi},out=${counter}`;
    process.env.BENCH_TRACE = trace;
    const profiles: Record<string, number[]> = {
        basic: [300, 2048, 2049, 16384],
        small: [1, 31, 32, 33, 255, 256, 257, 512],
        boundary: [1023, 1024, 1025, 2047, 4095, 4096, 4097],
    };
    const sizes = profiles[process.env.SIEFFS_PROFILE ?? "basic"];
    if (!sizes) throw new Error("Expected basic, small or boundary");
    const input = path.join(dir, "in");
    for (const n of sizes) {
        fs.writeFileSync(input, bytes("r", n));
        must(tool(v, image, ["put", `/r${n}.bin`, input]), "seed");
    }
    fs.copyFileSync(image, path.join(dir, "driver.bin"));
    const {session, panic} = await boot(v, image);
    if (!session) throw new Error(panic);
    const mark = () => [Number(fs.readFileSync(counter).readBigUInt64LE()), fs.statSync(trace).size];
    const rows: Sample[] = [];
    try {
        for (const op of ["read", "create", "replace"]) {
            for (const n of sizes) {
                const file = `/${op === "read" ? "r" : "w"}${n}.bin`;
                const data = bytes(op === "read" ? "r" : op, n);
                const start = mark();
                if (op === "read") {
                    if (!data.equals(await session.obex.getFile("/Data" + file))) throw new Error(file);
                } else {
                    await session.obex.putFile("/Data" + file, data);
                }
                await new Promise(r => setTimeout(r, 100));
                const end = mark();
                if (op !== "read" && !data.equals(await session.obex.getFile("/Data" + file))) throw new Error("readback " + file);
                rows.push({op, n, file, start, end});
                checks++;
                fs.writeFileSync(path.join(dir, "rows.json"), JSON.stringify(rows));
            }
        }
    } finally {
        await endSession(session);
    }
    compareIO(v, dir, rows);
}

const [suite = "all", which = "both"] = process.argv.slice(2);
console.log(`work in ${WORK}, ${JOBS} emulators at most`);
const SUITES: Record<string, (v: Volume, key: string) => Promise<void>> = {
    "driver-cuts": driverCuts, "phone-cuts": phoneCuts, roundtrip, order,
};
if (suite === "perf") {
    if (!VOLUMES[which] || !process.env.BENCH_QEMU) throw new Error("Use perf.sh el71 or perf.sh s75");
    SUITES.perf = perf;
}
const runs: Promise<void>[] = [];
for (const key of which === "both" ? ["el71", "s75"] : [which]) {
    for (const [name, fn] of Object.entries(SUITES)) {
        if (suite === name || suite === "all") {
            const v = VOLUMES[key];
            // Each suite of each phone in a directory of its own
            runs.push(fn(v, key).catch((e) => { check(false, `${key} ${name}: ${(e as Error).message}`); }));
        }
    }
}
await Promise.all(runs);
console.log(`${checks} checks, ${failures} failures`);
process.exit(failures ? 1 : 0);
