#!/usr/bin/env python3
"""Compile the original Tcl course scripts into flat data files.

The original game drives course setup through an embedded Tcl interpreter:
courses/<course>/course.tcl calls tux_course_dim, tux_elev, tux_tree_props,
tux_item_spec and friends, and each of those is a C callback registered in
course_load.c. There is no Tcl interpreter on the badge and there is not going
to be one, so the scripts run once here instead. tools/tcl2dat/record.tcl
sources the unmodified originals with every tux_* callback replaced by a proc
that prints one flat "kind<TAB>key=value" line; this tool runs that recorder
for every course and every weather condition, checks the results agree, and
writes out the equivalent data:

    assets/courses/index.dat           course pool, events, cups, races
    assets/courses/<slug>/course.dat   dimensions, grid size, tree and item types
    assets/courses/<slug>/elev.bin     nx*ny u8 height samples, grid order
    assets/courses/<slug>/terrain.bin  nx*ny u8: 0 ice, 1 rock, 2 snow
    assets/courses/<slug>/objects.bin  trees and items, 20 byte records
    assets/courses/<slug>/preview.png  128x128 thumbnail for the menus
    assets/lighting/<condition>.dat    lights, fog, sky for sunny/cloudy/night

Nothing on the badge is read as Tcl. A .dat file is the same tab separated
records the recorder prints, so a generated file can be diffed against
"tclsh tools/tcl2dat/record.tcl <data-dir> bunny_hill sunny", and the loader in
main/course.c is a dozen lines of string splitting.

Heightmaps are dumped in the game's own grid order. elev_cb writes
ELEV(nx-1-x, ny-1-y) while reading row y of the SGI image bottom-first, so byte
i + j*nx of elev.bin is exactly the node the original would have called
ELEV(i, j) and the badge flips nothing. The stored byte is the raw greyscale
sample, not a height: base height, elevation scale and the slope term are three
constants the badge applies itself, which keeps mirroring a pure index swap.

Trees are where the port deliberately departs from the original. trees_cb sizes
each instance with rand(), so a course looked slightly different every time it
was loaded. Here the variation is drawn from a stream seeded by the course name
and baked into objects.bin, so a course is the same course every run -- which
is what save games and lap times actually need.

    python3 tools/tcl2dat.py             # regenerate assets/courses, assets/lighting
    python3 tools/tcl2dat.py --check     # fail if the shipped files are stale
    python3 tools/tcl2dat.py --src DIR   # where tuxracer-data-0.61 lives
"""

import argparse
import hashlib
import random
import struct
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sgi2png
import sgiread

ROOT = Path(__file__).resolve().parent.parent
SRC_DEFAULT = ROOT.parent / "tuxracer" / "tuxracer-data-0.61"
OUT_DIR = ROOT / "assets"
RECORDER = Path(__file__).resolve().parent / "tcl2dat" / "record.tcl"

CONDITIONS = ("sunny", "cloudy", "night")

# course_load.c: ICE_IMG_VAL, ROCK_IMG_VAL, SNOW_IMG_VAL, indexed Ice Rock Snow.
TERRAIN_VALUES = (0, 127, 255)

# trees_cb refuses more than this many instances of either kind.
MAX_OBJECTS = 8192

# kind, type index, flags, pad, x, z, height, diameter
OBJ_STRUCT = struct.Struct("<BBBB4f")
KIND_TREE, KIND_ITEM = 0, 1
FLAG_COLLECTABLE, FLAG_DRAWABLE, FLAG_NORMAL = 1, 2, 4


def fail(message):
    raise SystemExit(message)


# Every kind record.tcl can print. A kind that is not here means the data
# package started calling something this transpiler does not know about, which
# is exactly the case where silently dropping it would be worst.
KNOWN_KINDS = {
    "phase", "done", "course", "course_name", "course_author", "course_dim",
    "course_angle", "elev_scale", "base_height_value", "start_pt", "friction",
    "elev", "terrain", "trees", "terrain_tex", "tree_type", "item_type",
    "tree_deprecated", "texture", "bind", "open_course", "event", "cup",
    "race", "music", "music_bind", "sound", "sound_bind", "font_load",
    "font_bind", "keyframe", "light", "fog", "particle_colour", "param",
}


class Rec:
    """One recorder line: a kind plus its key=value fields, in printed order."""

    def __init__(self, kind, fields, order, where):
        self.kind = kind
        self.fields = fields
        self.order = order
        self.where = where

    def get(self, key, default=None):
        if key in self.fields:
            return self.fields[key]
        if default is None:
            fail(f"{self.where}: {self.kind} record has no '{key}'")
        return default

    def num(self, key, default=None):
        text = self.get(key, default)
        try:
            return float(text)
        except (TypeError, ValueError):
            fail(f"{self.where}: {key}={text!r} is not a number")

    def words(self, key, default=""):
        return self.get(key, default).split()


def parse(text, source):
    """Recorder stdout -> Rec objects, one per line."""
    recs = []
    for number, line in enumerate(text.splitlines(), 1):
        if not line.strip():
            continue
        where = f"{source}:{number}"
        parts = line.split("\t")
        kind, fields, order = parts[0], {}, []
        for field in parts[1:]:
            if "=" not in field:
                fail(f"{where}: field {field!r} has no '='")
            key, value = field.split("=", 1)
            if key in fields:
                fail(f"{where}: duplicate key '{key}'")
            fields[key] = value
            order.append(key)
        if kind not in KNOWN_KINDS:
            fail(f"{where}: unknown record kind {kind!r}; teach record.tcl "
                 "and this tool about it instead of ignoring it")
        recs.append(Rec(kind, fields, order, where))
    return recs


def run_recorder(src, slug, condition):
    """Source the unmodified course scripts once and capture what they call."""
    proc = subprocess.run(
        ["tclsh", str(RECORDER), str(src), slug, condition],
        capture_output=True, text=True)
    if proc.returncode != 0:
        fail(f"record.tcl failed for {slug}/{condition} "
             f"(exit {proc.returncode}):\n{proc.stderr.strip()}")
    return parse(proc.stdout, f"{slug}/{condition}")


def discover(src):
    """Course slugs, relative to courses/, exactly how the game names them."""
    courses = src / "courses"
    slugs = []
    for path in sorted(courses.rglob("course.tcl")):
        slug = path.parent.relative_to(courses).as_posix()
        if slug.split("/")[0] != "common":
            slugs.append(slug)
    if not slugs:
        fail(f"no course.tcl under {courses}")
    return slugs


def fmt(value):
    """Quote a value that contains a space, so one field stays one field."""
    text = str(value)
    return f'"{text}"' if " " in text else text


def record(kind, /, **fields):
    """One line of a generated .dat file, in the order the keys were passed.

    kind is positional only on purpose: terrain_tex has a field called kind,
    and a course has one called name.
    """
    return "\t".join([kind] + [f"{key}={fmt(value)}"
                               for key, value in fields.items()])


def text_bytes(lines):
    return ("\n".join(lines) + "\n").encode("utf-8")


def texture_targets(recs, src):
    """Texture name -> asset path, with the tux_bind_texture names folded in.

    Non-preview art always lands in assets/textures/<basename>.png, which is
    what tools/sgi2png.py writes; previews belong to their course directory
    instead. The badge looks textures up by the bound name, so both maps come
    back here.
    """
    targets = {}
    for rec in recs:
        if rec.kind != "texture":
            continue
        path = Path(rec.get("value"))
        if path.name == "preview.rgb":
            target = path.relative_to(src).with_suffix(".png").as_posix()
        else:
            target = pool_texture(path, rec.where)
        targets[rec.get("name")] = target

    bound = {}
    for rec in recs:
        if rec.kind != "bind":
            continue
        texture = rec.get("texture")
        if texture not in targets:
            fail(f"{rec.where}: binds unknown texture {texture!r}")
        bound[rec.get("name")] = targets[texture]
    return targets, bound


def pool_texture(path, where):
    """A shared texture's asset path, checked against what sgi2png wrote."""
    return check_asset("textures/" + Path(path).stem + ".png", where, "textures")


def check_asset(target, where, command):
    """A path in assets/ that another tool has to have produced first."""
    if not (OUT_DIR / target).is_file():
        fail(f"{where}: {target} is missing, run 'make {command}'")
    return target


def echo(rec, kind=None, skip=(), **extra):
    """Re-emit a record, keeping its fields in the order they were recorded."""
    fields = {key: rec.get(key) for key in rec.order if key not in skip}
    fields.update(extra)
    return record(kind or rec.kind, **fields)


# sunny_light.tcl, foggy_light.tcl and night_light.tcl all bind six sky faces.
SKY_SIDES = ("front", "right", "left", "back", "top", "bottom")

# game_config.c's forward_clip_distance, which the *_light.tcl files use as the
# far end of the fog and which is what the badge stops drawing beyond.
DEFAULT_CLIP = 75


def build_lighting(src, condition, recs):
    """One weather: the two course lights, fog, particle colour, sky, draw end."""
    _, bound = texture_targets(recs, src)
    lines = [echo(rec) for rec in recs
             if rec.kind in ("light", "fog", "particle_colour")]
    for side in SKY_SIDES:
        name = "sky_" + side
        if name not in bound:
            fail(f"{condition}: no {name} texture was bound")
        lines.append(record("sky", side=side, texture=bound[name]))
    lines.append(record("draw_distance", value=DEFAULT_CLIP))
    return text_bytes(lines)


def resolve_icon(rec, textures):
    """event / cup icon name -> the PNG the menus will actually draw.

    course_mgr.c's load_event/load_cup do bind_texture( name, icon ), so the
    -icon value is a plain tux_load_texture name rather than a bound name.
    """
    icon = rec.get("icon", "")
    if not icon:
        return {}
    if icon not in textures:
        fail(f"{rec.where}: icon {icon!r} was never loaded")
    return {"icon": textures[icon]}


def build_index(src, slugs, recs, previews):
    """courses/index.dat: the course pool and the event / cup / race tree.

    Both come out of tuxracer_init.tcl and are the same whatever course was
    loaded, so one run is enough. The pool is every course that exists -- the
    port lets you race any of them -- and the tree is the six tracks the
    Herring Run cup actually walks through.
    """
    targets, _ = texture_targets(recs, src)
    known = set(slugs)
    lines = []
    for rec in recs:
        if rec.kind == "open_course":
            slug = rec.get("course")
            if slug not in known:
                fail(f"{rec.where}: open_course {slug} has no course.tcl")
            lines.append(echo(rec, preview=previews[slug]))
        elif rec.kind in ("event", "cup"):
            lines.append(echo(rec, skip=("icon",), **resolve_icon(rec, targets)))
        elif rec.kind == "race":
            if rec.get("course") not in known:
                fail(f"{rec.where}: race on unknown course {rec.get('course')}")
            lines.append(echo(rec))
    return text_bytes(lines)


def build_audio(recs):
    """audio.dat: which track plays on which screen, which sample answers an event.

    tuxracer_init.tcl names its .it modules and .wav samples, and tools/
    it2mp3.py and tools/sfx2raw.py converted those files under the same stems,
    so the mapping carries across the format change. main/ can then key sounds
    off the same events the original did: tree_hit, item_collect, ice_sound.

    Music is recorded as a directory, not a file: the engine's MP3 source
    (se_mp3_create) plays a whole directory as one playlist, so a per-screen
    track is a directory holding that one track. See tools/it2mp3.py.
    """
    named = {}
    for rec in recs:
        if rec.kind == "music":
            stem = Path(rec.get("value")).stem
            check_asset(f"music/{stem}/{stem}.mp3", rec.where, "music")
            named[rec.get("name")] = "music/" + stem
        elif rec.kind == "sound":
            named[rec.get("name")] = check_asset(
                "sfx/" + Path(rec.get("value")).stem + ".raw",
                rec.where, "sfx")

    lines = []
    for rec in recs:
        if rec.kind == "music_bind":
            name = rec.get("name")
            if name not in named:
                fail(f"{rec.where}: music {name!r} was never loaded")
            lines.append(record("music", screen=rec.get("screen"),
                                dir=named[name], loop=rec.get("loop")))
        elif rec.kind == "sound_bind":
            files = []
            for name in rec.words("names"):
                if name not in named:
                    fail(f"{rec.where}: sound {name!r} was never loaded")
                files.append(named[name])
            lines.append(record("sound", event=rec.get("event"),
                                files=" ".join(files)))
    return text_bytes(lines)




def only(recs, kind, where):
    """The single record of a kind that a course run must contain."""
    found = [rec for rec in recs if rec.kind == kind]
    if len(found) != 1:
        fail(f"{where}: need exactly one {kind} record, found {len(found)}")
    return found[0]


def build_types(recs, targets, where):
    """tree_type / item_type records -> specs, and their lines in course.dat.

    Indexes have to stay in registration order: is_tree() scans types in that
    order for the nearest colour, and objects.bin stores the index, so the
    badge and this tool have to agree on what index N means.
    """
    tree_types, item_types, lines = [], [], []
    for rec in recs:
        if rec.kind == "tree_type":
            if int(rec.get("index")) != len(tree_types):
                fail(f"{rec.where}: tree_type index is not the next one")
            texture = targets.get(rec.get("texture", ""))
            if texture is None:
                fail(f"{rec.where}: tree texture {rec.get('texture')!r} "
                     "was never loaded")
            tree_types.append({
                "diam": rec.num("diam"), "height": rec.num("height"),
                "vary": rec.num("vary", 0.5), **spec_colour(rec),
            })
            lines.append(record("tree_type", index=len(tree_types) - 1,
                                name=rec.get("name"), diam=rec.get("diam"),
                                height=rec.get("height"), vary=rec.get("vary"),
                                texture=texture))
        elif rec.kind == "item_type":
            if int(rec.get("index")) != len(item_types):
                fail(f"{rec.where}: item_type index is not the next one")
            normal = rec.get("normal", "")
            texture = rec.get("texture", "")
            reset = rec.num("reset_point", 0) != 0
            nocollision = rec.num("collectable", 1) == 0 or reset
            item_types.append({
                "diam": rec.num("diam"), "height": rec.num("height"),
                "above_ground": rec.num("above_ground", 0.0),
                "reset_point": reset, "nocollision": nocollision,
                "normal": normal, **spec_colour(rec),
            })
            fields = {"index": len(item_types) - 1, "name": rec.get("name"),
                      "diam": rec.get("diam"), "height": rec.get("height"),
                      "above_ground": rec.get("above_ground"),
                      "collectable": 0 if nocollision else 1,
                      "reset_point": 1 if reset else 0}
            if texture:
                fields["texture"] = targets.get(texture) or fail(
                    f"{rec.where}: item texture {texture!r} was never loaded")
            if normal:
                fields["normal"] = normal
            lines.append(record("item_type", **fields))
    if not tree_types and not item_types:
        fail(f"{where}: no tree or item types were registered")
    return tree_types, item_types, lines


def build_course(src, slug, condition, recs):
    """One course run -> course.dat, elev.bin, terrain.bin, objects.bin.

    Course geometry does not depend on the weather: every non-lighting record
    a course prints is the same for sunny, cloudy and night (build_lighting
    checks that), which is why there is one course.dat and three lighting
    files rather than three copies of every course.
    """
    targets, bound = texture_targets(recs, src)
    where = f"{slug}/{condition}"
    folder = f"courses/{slug}"

    opens = [rec for rec in recs
             if rec.kind == "open_course" and rec.get("course") == slug]
    if len(opens) != 1:
        fail(f"{where}: {len(opens)} open_course records for {slug}")

    dim = only(recs, "course_dim", where)
    tree_types, item_types, type_lines = build_types(recs, targets, where)

    elev_img = sgiread.load(only(recs, "elev", where).get("value"))
    terrain_img = sgiread.load(only(recs, "terrain", where).get("value"))
    if (terrain_img.size_x, terrain_img.size_y) != (elev_img.size_x, elev_img.size_y):
        fail(f"{where}: terrain map is {terrain_img.size_x}x{terrain_img.size_y} "
             f"but elevation map is {elev_img.size_x}x{elev_img.size_y}; "
             "terrain_cb rejects that combination")
    nx, ny, elev_bin = flipped_plane0(elev_img)
    _, _, samples = flipped_plane0(terrain_img)
    terrain_bin = bytes(terrain_kind(value) for value in samples)

    num_trees, num_items, objects_bin = build_objects(
        slug, only(recs, "trees", where).get("value"), tree_types, item_types,
        float(dim.get("course_width")), float(dim.get("course_length")))

    preview = bound.get(slug)
    preview_png = None
    if preview:
        source = next(Path(rec.get("value")) for rec in recs
                      if rec.kind == "texture" and rec.get("name") == slug)
        preview_png = sgi2png.convert(source)
        if preview != folder + "/preview.png":
            fail(f"{where}: preview bound to {preview}, expected "
                 f"{folder}/preview.png")
    else:
        preview = pool_texture("nopreview.rgb", where)

    authors = [rec for rec in recs if rec.kind == "course_author"]
    bases = [rec for rec in recs if rec.kind == "base_height_value"]
    friction = only(recs, "friction", where)
    angle = only(recs, "course_angle", where)
    scale = only(recs, "elev_scale", where)
    start = only(recs, "start_pt", where)

    # start_pt_cb stores -y, so the value in a course.tcl is a distance down
    # the slope; the record keeps the world z the badge has to spawn Tux at,
    # including the same out-of-bounds fallback to 0.
    start_x = float(start.get("x"))
    start_z = float(start.get("z"))
    if not (0.0 < start_x < float(dim.get("course_width"))):
        print(f"warning: {where}: start_pt x={start_x} out of bounds, using 0")
        start_x = 0.0
    if not (0.0 < start_z < float(dim.get("course_length"))):
        print(f"warning: {where}: start_pt z={start_z} out of bounds, using 0")
        start_z = 0.0

    lines = [record("course", slug=slug,
                    name=only(recs, "course_name", where).get("value"),
                    author=authors[0].get("value") if authors else "",
                    description=opens[0].get("description")),
             record("dim", **{key: dim.get(key) for key in dim.order}),
             # nx/ny come from the elevation image, not from the course
             # dimensions: several courses sample the slope at half the world
             # spacing, and none of the shipped files pair up with course
             # width/length on their own. The badge needs the grid shape to
             # index elev.bin and terrain.bin, so it is stated outright.
             record("grid", nx=nx, ny=ny),
             record("angle", value=angle.get("value")),
             record("elev_scale", value=scale.get("value")),
             # reset_course() starts every course at 127 and only seven of
             # thirteen say otherwise; 127 is what elev_cb subtracts by default.
             record("base_height", value=bases[0].get("value") if bases else 127),
             record("start_pt", x=start_x, z=-start_z),
             record("friction", ice=friction.get("ice"),
                    rock=friction.get("rock"), snow=friction.get("snow"))]

    terrain_texs = [rec for rec in recs if rec.kind == "terrain_tex"]
    if len(terrain_texs) != 3:
        fail(f"{where}: need ice, rock and snow textures, found "
             f"{len(terrain_texs)}")
    for rec in terrain_texs:
        lines.append(record("terrain_tex", kind=rec.get("kind"),
                            texture=pool_texture(rec.get("value"), rec.where)))

    lines += type_lines
    lines.append(record("preview", value=preview))

    files = {
        f"{folder}/course.dat": text_bytes(lines),
        f"{folder}/elev.bin": elev_bin,
        f"{folder}/terrain.bin": terrain_bin,
        f"{folder}/objects.bin": objects_bin,
    }
    if preview_png:
        files[preview] = preview_png[1]

    stats = (f"{slug:26} {nx:>4}x{ny:<4}  {num_trees:>5} trees "
             f"{num_items:>4} items  {len(elev_bin) // 1024} KiB maps")
    return files, preview, stats


def flipped_plane0(img):
    """Channel 0 of an SGI image, in the order the game indexes it.

    elev_cb and terrain_cb read row y left to right and store what they read
    at (x, y) into ELEV(nx-1-x, ny-1-y). sgiread hands back rows in the order
    the format stores them, bottom first, same as the buffer image.c fills.
    So byte i + j*nx here is exactly the value the original would have handed
    to ELEV(i, j): the flip lives in the file, not in the renderer.
    """
    nx, ny = img.size_x, img.size_y
    plane = img.planes[0]
    out = bytearray(nx * ny)
    for j in range(ny):
        row = plane[ny - 1 - j]
        for i in range(nx):
            out[i + j * nx] = row[nx - 1 - i]
    return nx, ny, bytes(out)


def terrain_kind(value):
    """intensity_to_terrain(): nearest marker value, a tie going to the lower one."""
    best, best_dist = 0, abs(value - TERRAIN_VALUES[0])
    for index in (1, 2):
        dist = abs(value - TERRAIN_VALUES[index])
        if dist < best_dist:
            best, best_dist = index, dist
    return best


def spec_colour(rec):
    words = rec.words("colour")
    if len(words) < 3:
        fail(f"{rec.where}: colour {rec.get('colour')!r} needs r g b")
    red, green, blue = (int(float(word)) for word in words[:3])
    return {"red": red & 0xFF, "green": green & 0xFF, "blue": blue & 0xFF}


def match_colour(pixel, specs):
    """is_tree() / is_item(): nearest registered colour, strict <, ties early.

    The starting distance is the pixel's distance from black, so a black pixel
    matches nothing at all -- which is how the object map's background is
    ignored, and why a type registered as pure black can never be placed.
    """
    best, best_dist = None, pixel[0] + pixel[1] + pixel[2]
    for index, spec in enumerate(specs):
        dist = (abs(spec["red"] - pixel[0]) + abs(spec["green"] - pixel[1])
                + abs(spec["blue"] - pixel[2]))
        if dist < best_dist:
            best, best_dist = index, dist
    return best, best_dist


def seed_for(slug):
    """Stable per-course seed: the same course is the same size every run."""
    return int.from_bytes(hashlib.sha256(slug.encode("utf-8")).digest()[:8], "big")


def course_xy(sx, sy, x, y, course_width, course_length):
    """trees_cb's map pixel -> world position. Both maps run bottom to top."""
    return ((sx - x) / (sx - 1.0) * course_width,
            -(sy - y) / (sy - 1.0) * course_length)


def build_objects(slug, trees_map, tree_types, item_types,
                  course_width, course_length):
    """Scan an object map like trees_cb does and pack the instances it finds.

    Instances are grouped by type and, inside a type, kept in map order: the
    original's second pass exists to cut texture switching, and the badge
    renderer wants the same grouping. Tree size variation is drawn from a
    per-course stream rather than rand(), so a course is the same course every
    time and a saved lap time still means something.
    """
    img = sgiread.load(trees_map)
    if img.size_z < 3:
        fail(f"{trees_map}: {img.size_z} channels, object maps need r g b")
    sx, sy = img.size_x, img.size_y
    if sx < 2 or sy < 2:
        fail(f"{trees_map}: {sx}x{sy}, need at least 2x2")

    tree_at = [[] for _ in tree_types]
    item_at = [[] for _ in item_types]
    num_trees = num_items = 0
    for y in range(sy):
        for x in range(sx):
            pixel = [img.planes[z][y][x] for z in range(3)]
            tree_index, tree_dist = match_colour(pixel, tree_types)
            item_index, item_dist = match_colour(pixel, item_types)
            pos = course_xy(sx, sy, x, y, course_width, course_length)
            if tree_index is not None and tree_dist < item_dist:
                if num_trees >= MAX_OBJECTS:
                    fail(f"{trees_map}: more than {MAX_OBJECTS} trees")
                num_trees += 1
                tree_at[tree_index].append(pos)
            elif item_index is not None:
                if num_items >= MAX_OBJECTS:
                    fail(f"{trees_map}: more than {MAX_OBJECTS} items")
                num_items += 1
                item_at[item_index].append(pos)

    rng = random.Random(seed_for(slug))
    blob = bytearray()
    for index, spec in enumerate(tree_types):
        for x, z in tree_at[index]:
            vary = spec["vary"]
            scale = rng.random() * vary * 2 - vary
            height = spec["height"] + scale * spec["height"]
            diam = (height / spec["height"]) * spec["diam"]
            blob += OBJ_STRUCT.pack(KIND_TREE, index, FLAG_DRAWABLE, 0,
                                    x, z, height, diam)
    for index, spec in enumerate(item_types):
        flags = 0 if spec["reset_point"] else FLAG_DRAWABLE
        if not spec["nocollision"]:
            flags |= FLAG_COLLECTABLE
        if spec["normal"]:
            flags |= FLAG_NORMAL
        for x, z in item_at[index]:
            blob += OBJ_STRUCT.pack(KIND_ITEM, index, flags, 0, x, z,
                                    spec["height"], spec["diam"])
    return num_trees, num_items, bytes(blob)
def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--src", default=str(SRC_DEFAULT),
                    help="where tuxracer-data-0.61 is unpacked")
    ap.add_argument("--check", action="store_true",
                    help="re-derive to memory and fail if a shipped file differs")
    args = ap.parse_args()

    src = Path(args.src)
    if not src.is_dir():
        fail(f"data directory not found: {src}\n"
             "Unpack tuxracer-data-0.61 there, or pass --src.")
    if not RECORDER.is_file():
        fail(f"no recorder at {RECORDER}")

    slugs = discover(src)
    files, previews, stats, lighting = {}, {}, [], {}

    for slug in slugs:
        runs = {condition: run_recorder(src, slug, condition)
                for condition in CONDITIONS}
        for condition in CONDITIONS:
            blob = build_lighting(src, condition, runs[condition])
            previous = lighting.get(condition)
            if previous is not None and previous != blob:
                fail(f"{slug}/{condition}: lighting differs from an earlier "
                     "course; sunny_light.tcl, foggy_light.tcl and "
                     "night_light.tcl are the same for every course")
            lighting[condition] = blob

        course_files, preview, line = build_course(src, slug, CONDITIONS[0],
                                                   runs[CONDITIONS[0]])
        files.update(course_files)
        previews[slug] = preview
        stats.append(line)

    # The pool and the audio bindings come from tuxracer_init.tcl, so the last
    # course's run is as good a source as any other.
    shared = runs[CONDITIONS[0]]
    files["courses/index.dat"] = build_index(src, slugs, shared, previews)
    files["audio.dat"] = build_audio(shared)
    for condition in CONDITIONS:
        files[f"lighting/{condition}.dat"] = lighting[condition]

    if args.check:
        bad = 0
        for rel, data in sorted(files.items()):
            dst = OUT_DIR / rel
            same = dst.is_file() and digest(dst.read_bytes()) == digest(data)
            print(("ok      " if same else "STALE   ") + rel)
            bad += 0 if same else 1
        mine = {path.relative_to(OUT_DIR).as_posix()
                for path in OUT_DIR.rglob("*") if path.is_file()}
        mine = {rel for rel in mine
                if rel.startswith(("courses/", "lighting/")) or rel == "audio.dat"}
        for rel in sorted(mine - set(files)):
            print(f"EXTRA   {rel}: nothing generated it")
            bad += 1
        if bad:
            print("stale -- run 'make courses'")
        return 1 if bad else 0

    for rel, data in sorted(files.items()):
        dst = OUT_DIR / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
    for line in stats:
        print(f"course  {line}")
    print(f"{len(files)} files, {sum(len(d) for d in files.values()) // 1024} KiB "
          f"under {OUT_DIR.relative_to(ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
