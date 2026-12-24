"""Makes a texture pack the Switch loads quickly from ordinary ones (folders of tex1_<w>x<h>_<hash>_<format>.png).

  python make_bc7_pack.py <out folder> <pack folder> [<pack folder> ...] [--scale 2] [--name TEXT] [--jobs N]

The packs are taken in the order given: where two have the same texture, the first one's is used, as the game does with its
list. Every texture is brought to --scale times the game's own size (never enlarged), its smaller levels are made, and all of
it is compressed to BC7, which the graphics chip reads as it is: a quarter of the memory and of the memory traffic, and no
PNG to unpack while playing. The result is one file, textures.bc7, with a pack.json beside it; the game (runtime/.../textures.cpp)
reads it on every system. It holds the game's art, so keep it to yourself.

textures.bc7, little-endian: "PWRTEXBC", u32 version 1, u32 count, then for each texture
  u64 hash (the PNG's name), u64 offset, u32 size, u16 width, u16 height, u16 own width, u16 own height, u8 levels, u8 format, u16 0
and the blocks, all levels of one texture in a row, the largest first, rows in the order the game uploads them (flipped like
the PNGs). Needs Python with numpy and Pillow, and gcc or clang once, for the encoder (bc7enc, Rich Geldreich, MIT or public domain).
"""
import argparse, ctypes, json, multiprocessing as mp, os, re, shutil, struct, subprocess, sys, tempfile, time

import numpy as np
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
NAME = re.compile(r"tex1_(\d+)x(\d+)_([0-9a-f]+)_(\d+)", re.I)
GLUE = r"""
#include "bc7enc.c"
#ifdef _WIN32
__declspec(dllexport)
#endif
void bc7_image(const unsigned char *px, int w, int h, unsigned char *out) {
    static int ready; if (!ready) { bc7enc_compress_block_init(); ready = 1; }
    bc7enc_compress_block_params p; bc7enc_compress_block_params_init(&p); bc7enc_compress_block_params_init_linear_weights(&p);
    p.m_uber_level = 1; p.m_max_partitions_mode = 32;
    for (int y = 0; y < h; y += 4) for (int x = 0; x < w; x += 4, out += 16) {
        unsigned char b[64];
        for (int j = 0; j < 4; j++) for (int i = 0; i < 4; i++) {
            const int sx = x + i < w ? x + i : w - 1, sy = y + j < h ? y + j : h - 1;
            const unsigned char *s = px + ((size_t)sy * w + sx) * 4; unsigned char *d = b + (j * 4 + i) * 4;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = s[3];
        }
        bc7enc_compress_block(out, b, &p);
    }
}
"""
lib = None


def build_encoder():
    out = os.path.join(tempfile.gettempdir(), "pwr-bc7enc.dll" if os.name == "nt" else "pwr-bc7enc.so")
    if not os.path.exists(out):
        c = os.path.join(tempfile.mkdtemp(), "glue.c")
        open(c, "w").write(GLUE)
        cc = next((x for x in ("gcc", "clang", "cc", "C:/msys64/ucrt64/bin/gcc.exe") if shutil.which(x)), None)
        if not cc:
            sys.exit("gcc or clang is needed for the encoder")
        env = dict(os.environ, PATH=os.path.dirname(shutil.which(cc)) + os.pathsep + os.environ["PATH"])
        subprocess.run([cc, "-O3", "-shared", "-fPIC", "-static-libgcc", "-I", os.path.join(HERE, "bc7enc"), c, "-o", out, "-lm"], check=True, env=env)
    return out


def start(path):
    global lib
    lib = ctypes.CDLL(path)
    lib.bc7_image.argtypes = [ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_char_p]


def shrink(a, w, h):
    """To w x h: the color weighted by alpha (a clear texel's color, often black, stays out of the edges), but plain where
    nothing is left of the alpha: some of the game's textures keep a mask there, and their color counts all the same."""
    im = Image.fromarray(a)
    weighted = np.asarray(im.resize((w, h), Image.LANCZOS), np.float32)
    plain = np.dstack([np.asarray(im.getchannel(c).resize((w, h), Image.LANCZOS), np.float32) for c in range(3)])
    k = np.clip(weighted[..., 3:4] / 16.0, 0, 1)
    return np.dstack([plain * (1 - k) + weighted[..., :3] * k, weighted[..., 3:4]]).round().clip(0, 255).astype(np.uint8)


def half(a):
    h, w = a.shape[0] // 2, a.shape[1] // 2
    f = a.astype(np.float32).reshape(h, 2, w, 2, 4)
    al = f[..., 3:4]
    total = al.sum((1, 3))
    plain, weighted = f[..., :3].mean((1, 3)), (f[..., :3] * al).sum((1, 3)) / np.maximum(total, 1)
    return np.dstack([np.where(total > 0, weighted, plain), total / 4]).round().clip(0, 255).astype(np.uint8)


def one(job):
    key, ow, oh, fmt, path, scale, flip = job
    a = np.asarray(Image.open(path).convert("RGBA"))
    w, h = min(a.shape[1], ow * scale), min(a.shape[0], oh * scale)
    if (a.shape[1], a.shape[0]) != (w, h):
        a = shrink(a, w, h)
    if flip:
        a = a[::-1]
    a = np.ascontiguousarray(a)
    blocks, levels = [], 0
    while True:
        lh, lw = a.shape[:2]
        out = ctypes.create_string_buffer(((lw + 3) // 4) * ((lh + 3) // 4) * 16)
        lib.bc7_image(a.tobytes(), lw, lh, out)
        blocks.append(out.raw)
        levels += 1
        if lw % 2 or lh % 2 or min(lw, lh) <= 4:
            break
        a = half(a)
    return key, ow, oh, fmt, w, h, levels, b"".join(blocks)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("out"), p.add_argument("packs", nargs="+"), p.add_argument("--scale", type=int, default=2)
    p.add_argument("--name", default="Texture pack for the Switch"), p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 4) - 8))
    a = p.parse_args()
    jobs, flips, taken = {}, None, []
    for pack in a.packs:
        n = 0
        opts = {}
        if os.path.exists(os.path.join(pack, "pack.json")):
            opts = json.load(open(os.path.join(pack, "pack.json"), encoding="utf-8")).get("options", {})
        if opts.get("use_new_hash", False):
            sys.exit(pack + ": named by the new hash, which this tool does not mix in")
        flip = opts.get("flip_png_files", True)
        for r, ds, fs in os.walk(pack):
            ds.sort(key=str.lower)
            for f in sorted(fs, key=str.lower):
                m = NAME.match(f)
                if not m or not f.lower().endswith(".png") or ("_mip" in f.lower() and "_mip0." not in f.lower()):
                    continue
                key = int(m[3], 16)
                if key not in jobs:
                    jobs[key] = (key, int(m[1]), int(m[2]), int(m[4]), os.path.join(r, f), a.scale, flip)
                    n += 1
        taken.append((pack, n))
        print(f"{pack}: {n} textures taken")
    dll, t = build_encoder(), time.time()
    os.makedirs(a.out, exist_ok=True)
    work, final = os.path.join(a.out, "textures.bc7.part"), os.path.join(a.out, "textures.bc7")
    order, index, at = sorted(jobs), [], 16 + 32 * len(jobs)
    with open(work, "wb") as f, mp.Pool(a.jobs, start, (dll,)) as pool:
        f.seek(at)
        for key, ow, oh, fmt, w, h, levels, data in pool.imap(one, [jobs[k] for k in order], 4):
            index.append(struct.pack("<QQIHHHHBBH", key, at, len(data), w, h, ow, oh, levels, fmt, 0))
            f.write(data)
            at += len(data)
        f.seek(0)
        f.write(b"PWRTEXBC" + struct.pack("<II", 1, len(index)) + b"".join(index))
    os.replace(work, final)
    json.dump({"version": "1.0.0", "description": a.name,
               "options": {"flip_png_files": True, "use_new_hash": False}}, open(os.path.join(a.out, "pack.json"), "w"), indent=4)
    print(f"{final}: {len(index)} textures, {at / 1048576:.0f} MB, {time.time() - t:.0f} s")


if __name__ == "__main__":
    main()
