#!/usr/bin/env python3
"""Builds NSA's 3D HOME Menu banner (meta/banner_3ds.cgfx) with pycgfx.

  python tools/banner3d/make-banner.py [OUT.cgfx] [--gltf-only]

The picture is the flat banner of tools/make_branding.py (same colours, same pixel font), drawn SCALE times bigger
and cut into layers at different depths: the navy plate at the back, the name a little in front, and the three
windows each one step in front of the one before, so that with the 3D slider up they stack towards the viewer.

Needs pycgfx (github.com/skyfloogle/pycgfx, MIT) cloned next to this repository (or PYCGFX_DIR pointing at it) and
`pip install gltflib Pillow`. The method is the one of the Sonic Mania 3DS port's banner (tools/banner3d there):

- The CGFX must be written by pycgfx: files written by other tools hang the HOME Menu. It must stay under 512 KB.
- The HOME Menu turns the whole model, so every piece is a YAxial billboard node at the origin with its geometry,
  depth included, in its vertices: the stack always faces the camera. No sway: moving the pieces happens in the
  turning space and looks like bouncing.
- The camera is pycgfx's banner camera: at (0, 1, 44.786), 30 degrees of field of view, 10 pixels a unit at z 0. A
  plane in front is made smaller by its perspective so that it looks the size it was drawn.
- Materials unlit (the texture as it is, alpha tested), textures RGBA5551 (RGBA8 does not work in the HOME Menu),
  at most 256 pixels a side (bigger layers are cut into pieces and packed into atlases).
"""
import base64, io, json, os, struct, sys
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT_DIR = os.path.join(HERE, "..", "..")
sys.path.insert(0, os.path.join(ROOT_DIR, "tools"))
from make_branding import BLUE, BLUE_LIGHT, NAVY, WHITE, SOFT, text, width   # noqa: E402

PYCGFX = os.environ.get("PYCGFX_DIR") or os.path.join(ROOT_DIR, "..", "pycgfx")
sys.path.insert(0, PYCGFX)

CAMERA_Z, CAMERA_Y = 44.786, 1.0
PX_PER_UNIT = 10.0
MAX_CGFX = 512 * 1024
ATLAS = 256
GUTTER = 2

# The flat banner's size (256 x 128): on a New 3DS a plate 1.5 times bigger (384 x 192, nearly the whole screen) showed
# only inside an oval, white around it. The Sonic Mania port's banner keeps within about 288 x 188.
SCALE = 1
W, H = int(256 * SCALE), int(128 * SCALE)
# SPIN: the HOME Menu turns every banner round (one turn in about 10 seconds); the banner turns with it, as a card with
# the windows standing out of its front and a plain back. Every plane is drawn on both sides: as the card turns edge on
# and past it, the windows stay where they are, seen from behind, until the plate (depth tested) covers them; drawn on
# one side only they vanished the moment they went edge on. Without SPIN every piece is a billboard and
# the banner always faces the viewer.
SPIN = True
# Depth of each layer in banner units, towards the viewer. Still: the HOME Menu's screen plane is not at 0 but near 11
# (on a New 3DS a window at 11 showed on the screen, everything at 0 to 8.5 behind it). The plate and the name sit
# there: white on navy ghosts badly (crosstalk) away from it. The plate is a hair behind the name, not on it: the same
# depth would flicker. The windows come out in front; the camera's near plane is at 18.3.
# Spinning: the HOME Menu turns the model round depth 0, so the card is centred there (else it would orbit).
# The plate's back is BACK_GAP behind it.
BACK_GAP = 0.2
DEPTH = ({"plate": -1.5, "name": -1.3, "card0": 0.0, "card1": 1.5, "card2": 3.0} if SPIN else
         {"plate": 10.8, "name": 11.0, "card0": 12.5, "card1": 14.0, "card2": 15.5})
CARDS = [(142, 14, BLUE), (162, 38, BLUE_LIGHT), (182, 62, SOFT)]


def s(v):
    return round(v * SCALE)


def layers():
    """(name, RGBA picture of the whole banner with only that layer) in drawing order."""
    out = []
    plate = Image.new("RGBA", (W, H))
    ImageDraw.Draw(plate).rectangle([0, 0, W - 1, H - 1], fill=NAVY + (255,))   # square corners, like the flat banner
    out.append(("plate", plate))

    name = Image.new("RGBA", (W, H))
    d = ImageDraw.Draw(name)
    font = int(6 * SCALE)
    text(d, s(16), s(34), "NSA", font, WHITE + (255,))
    d.rectangle([s(16), s(92), s(16) + width("NSA", font) - 1, s(96) - 1], fill=BLUE_LIGHT + (255,))
    out.append(("name", name))

    for i, (x, y, c) in enumerate(CARDS):
        card = Image.new("RGBA", (W, H))
        d = ImageDraw.Draw(card)
        d.rounded_rectangle([s(x), s(y), s(x + 70), s(y + 46)], s(7), fill=c + (255,))
        bar = (NAVY if c == SOFT else WHITE) + (255,)
        d.rectangle([s(x + 8), s(y + 10), s(x + 35) - 1, s(y + 13) - 1], fill=bar)
        d.rectangle([s(x + 8), s(y + 20), s(x + 51) - 1, s(y + 22) - 1], fill=bar)
        out.append((f"card{i}", card))
    return out


def pieces(img):
    """The picture's content cut into pieces that fit an atlas: (x, y, piece)."""
    box = img.getbbox()
    img = img.crop(box)
    limit = ATLAS - GUTTER
    nx, ny = -(-img.width // limit), -(-img.height // limit)
    out = []
    for j in range(ny):
        for i in range(nx):
            x0, x1 = img.width * i // nx, img.width * (i + 1) // nx
            y0, y1 = img.height * j // ny, img.height * (j + 1) // ny
            out.append((box[0] + x0, box[1] + y0, img.crop((x0, y0, x1, y1))))
    return out


class Atlases:
    """Shelf packing of pieces into ATLAS x ATLAS textures."""
    def __init__(self):
        self.pages = []

    def place(self, piece):
        w, h = piece.width + GUTTER, piece.height + GUTTER
        for n, (page, shelves) in enumerate(self.pages):
            for k, (y, sh, x) in enumerate(shelves):
                if h <= sh and x + w <= ATLAS:
                    shelves[k] = (y, sh, x + w)
                    page.paste(piece, (x, y))
                    return n, x, y
            top = shelves[-1][0] + shelves[-1][1] if shelves else 0
            if top + h <= ATLAS:
                shelves.append((top, h, w))
                page.paste(piece, (0, top))
                return n, 0, top
        self.pages.append([Image.new("RGBA", (ATLAS, ATLAS)), []])
        return self.place(piece)


class Scene:
    def __init__(self):
        self.g = {"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}],
                  "nodes": [{"name": "COMMON", "children": [1]}, {"name": "world"}], "meshes": [], "materials": [],
                  "textures": [], "images": [],
                  "samplers": [{"magFilter": 9728, "minFilter": 9728, "wrapS": 33071, "wrapT": 33071}],
                  "accessors": [], "bufferViews": [], "buffers": []}
        self.bin = bytearray()

    def view(self, data, target):
        while len(self.bin) % 4:
            self.bin.append(0)
        self.g["bufferViews"].append({"buffer": 0, "byteOffset": len(self.bin), "byteLength": len(data), "target": target})
        self.bin += data
        return len(self.g["bufferViews"]) - 1

    def accessor(self, values, kind, comp, target):
        flat = [c for v in values for c in (v if isinstance(v, tuple) else (v,))]
        fmt = {5126: "f", 5123: "H"}[comp]
        a = {"bufferView": self.view(struct.pack(f"<{len(flat)}{fmt}", *flat), target), "componentType": comp,
             "count": len(values), "type": kind}
        if kind == "VEC3":
            a["min"] = [min(v[i] for v in values) for i in range(3)]
            a["max"] = [max(v[i] for v in values) for i in range(3)]
        self.g["accessors"].append(a)
        return len(self.g["accessors"]) - 1

    def material(self, page, img):
        while len(self.g["materials"]) <= page:
            self.g["materials"].append(None)
        if self.g["materials"][page] is None:
            buf = io.BytesIO()
            img.save(buf, "PNG")
            self.g["images"].append({"name": f"atlas{page}", "uri": "data:image/png;base64," + base64.b64encode(buf.getvalue()).decode()})
            self.g["textures"].append({"source": len(self.g["images"]) - 1, "sampler": 0})
            self.g["materials"][page] = {"name": f"atlas{page}", "alphaMode": "MASK", "alphaCutoff": 0.5, "doubleSided": True,
                                         "pbrMetallicRoughness": {"baseColorTexture": {"index": len(self.g["textures"]) - 1},
                                                                  "metallicFactor": 0, "roughnessFactor": 1}}
        return page

    def plane(self, name, page, ax, ay, tw, th, px, py, z, back=False, w=None, h=None):
        """A quad showing the atlas page's (ax, ay, tw, th) pixels over the banner's w x h pixels at (px, py) (the same
        size unless given), at depth z.
        back: its x mirrored round the middle, which also turns it to face away from the viewer: from behind, it shows
        where it shows from the front, and reads right."""
        k = PX_PER_UNIT * CAMERA_Z / (CAMERA_Z - z)
        w, h = w or tw, h or th
        pos, uv = [], []
        for j in (0, 1):
            for i in (0, 1):
                sx, sy = px + w * i, py + h * j
                pos.append(((W / 2 - sx if back else sx - W / 2) / k, CAMERA_Y + (H / 2 - sy) / k, z))
                uv.append(((ax + tw * i) / ATLAS, (ay + th * j) / ATLAS))
        prim = {"attributes": {"POSITION": self.accessor(pos, "VEC3", 5126, 34962),
                               "NORMAL": self.accessor([(0.0, 0.0, -1.0 if back else 1.0)] * 4, "VEC3", 5126, 34962),
                               "TEXCOORD_0": self.accessor(uv, "VEC2", 5126, 34962)},
                "indices": self.accessor([2, 3, 0, 3, 1, 0], "SCALAR", 5123, 34963),
                "material": page}
        self.g["meshes"].append({"name": name, "primitives": [prim]})
        self.g["nodes"].append({"name": name, "mesh": len(self.g["meshes"]) - 1})
        node = len(self.g["nodes"]) - 1
        self.g["nodes"][0]["children"].append(node)
        return node

    def save(self, path):
        self.g["buffers"] = [{"byteLength": len(self.bin), "uri": "data:application/octet-stream;base64," +
                              base64.b64encode(bytes(self.bin)).decode()}]
        with open(path, "w") as f:
            json.dump(self.g, f)


def build(out, gltf_only=False):
    s_, atlases, pending = Scene(), Atlases(), []
    preview = Image.new("RGBA", (W, H))
    # The back is only the plate's: a plain card, opaque, that hides the front's pieces (both-sided) as it turns.
    back_z = {"plate": DEPTH["plate"] - BACK_GAP}
    for name, img in layers():
        preview.alpha_composite(img)
        box = img.getbbox()
        colours = img.crop(box).getcolors(2)
        if colours and len(colours) == 1:
            # One colour (the plate): a small swatch stretched over the whole rectangle, its middle texels only.
            page, ax, ay = atlases.place(Image.new("RGBA", (8, 8), colours[0][1]))
            cuts = [(box[0], box[1], ax + 2, ay + 2, 4, 4, box[2] - box[0], box[3] - box[1])]
        else:
            cuts = []
            for px, py, piece in pieces(img):
                page, ax, ay = atlases.place(piece)
                cuts.append((px, py, ax, ay, piece.width, piece.height, piece.width, piece.height))
        for px, py, ax, ay, tw, th, w, h in cuts:
            pending.append((f"{name}_{px}_{py}", page, ax, ay, tw, th, px, py, w, h, DEPTH[name], False))
            if SPIN and name in back_z:   # the back reuses the front's texture, mirrored
                z = back_z[name]
                pending.append((f"{name}_back_{px}_{py}", page, ax, ay, tw, th, px, py, w, h, z, True))
    nodes = [s_.plane(n, s_.material(p, atlases.pages[p][0]), ax, ay, tw, th, px, py, z, back, w, h)
             for n, p, ax, ay, tw, th, px, py, w, h, z, back in pending]
    billboards = [] if SPIN else nodes
    for v in s_.g["bufferViews"]:
        if v.get("target") is None:
            v.pop("target", None)
    base = os.path.splitext(out)[0]
    preview.save(base + "-preview.png")
    gltf_path = base + ".gltf"
    s_.save(gltf_path)
    print(f"{len(pending)} planes on {len(atlases.pages)} atlases -> {gltf_path}")
    if gltf_only:
        return

    import gltflib
    from main import convert_gltf, write
    from cgfx.sobj import BillboardMode

    cgfx = convert_gltf(gltflib.GLTF.load(gltf_path, load_file_resources=True))
    model = cgfx.data.models["COMMON"]
    for node in billboards:
        model.skeleton.bones[s_.g["nodes"][node]["name"]].billboard_mode = BillboardMode.YAxial
    unlit(model)
    to_rgba5551(cgfx, s_)
    data = write(cgfx)
    with open(out, "wb") as f:
        f.write(data)
    print(f"{len(data)} bytes -> {out}" + ("  (OVER the 512 KB limit!)" if len(data) > MAX_CGFX else ""))
    os.remove(gltf_path)


def unlit(model):
    """The texture as it is: no lighting, alpha from the texture (for the alpha test)."""
    from cgfx.mtob import MTOBFlag
    for mtob in iter_dict(model.materials):
        c = mtob.fragment_shader.texture_combiners
        c[0].src_rgb = c[0].src_alpha = 0x003
        c[0].combine_rgb = c[0].combine_alpha = 0
        for k in range(1, len(c)):
            c[k].src_rgb = c[k].src_alpha = 0xFFF
            c[k].combine_rgb = c[k].combine_alpha = 0
        mtob.flags = MTOBFlag(0)


def to_rgba5551(cgfx, scene):
    from cgfx.swizzler import swizzle
    from cgfx.txob import TextureFormat
    images = {img["name"]: img for img in scene.g["images"]}
    for txob in iter_dict(cgfx.data.textures):
        im = Image.open(io.BytesIO(base64.b64decode(images[txob.name]["uri"].split(",", 1)[1]))).convert("RGBA")
        txob.hw_format = TextureFormat.RGBA5551
        txob.pixel_based_image.data = swizzle(im.transpose(Image.Transpose.FLIP_TOP_BOTTOM), TextureFormat.RGBA5551)


def iter_dict(d):
    return [n.content for n in d.dict.nodes[1:]]


if __name__ == "__main__":
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    build(args[0] if args else os.path.join(ROOT_DIR, "meta", "banner_3ds.cgfx"), gltf_only="--gltf-only" in sys.argv)
