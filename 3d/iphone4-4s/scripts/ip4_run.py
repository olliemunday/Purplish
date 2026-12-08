# Headless driver: Blender -b --factory-startup --python ip4_run.py -- <stage> [args]
#   views <collection|all> <view,view|all> [scale] [samples]   renders into model/final (or OUT=dir)
#   swatch | export | blend | compare | all
import bpy, sys, os, json, time
BUILD_DIR = os.path.dirname(os.path.abspath(__file__))
MODEL_DIR = os.path.dirname(BUILD_DIR)
for _n in ("lib", "geo", "mats", "marks", "scene", "earpiece", "render", "export", "final"):
    _p = os.path.join(BUILD_DIR, "ip4_%s.py" % _n)
    exec(compile(open(_p).read(), _p, "exec"), globals())

argv = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else ["all"]
stage = argv[0]
FINAL = os.environ.get("OUT", os.path.join(MODEL_DIR, "final"))
SCRATCH = os.environ.get("SCRATCH", "/tmp")
os.makedirs(FINAL, exist_ok=True)
ALL = [c for cws in MODELS.values() for (cw, c) in cws]
t0 = time.time()

clear_default_scene()
setup_cycles(); setup_world()
info = {"4": assemble("4", markings, 0), "4s": assemble("4s", markings, 2)}
print("ASSEMBLED", json.dumps(info), "%.1fs" % (time.time() - t0))


def do_views(cols, names, scale, samples):
    for c in cols:
        for p in final_views(c, FINAL, samples=samples, scale=scale, names=names):
            print("RENDER", p, "%.0fs" % (time.time() - t0)); sys.stdout.flush()


def do_compare():
    f = lambda c, v: os.path.join(FINAL, "%s_%s.png" % (c, v))
    for tag in ("black", "white"):
        a, b = "iphone4_" + tag, "iphone4s_" + tag
        side_by_side([f(a, "side_left"), f(b, "side_left"), f(a, "side_right"), f(b, "side_right")], os.path.join(FINAL, "compare_4_vs_4s_%s_sides.png" % tag))
        side_by_side([f(a, "front"), f(b, "front"), f(a, "back"), f(b, "back")], os.path.join(FINAL, "compare_4_vs_4s_%s_front_back.png" % tag))
        side_by_side([f(a, "top"), f(b, "top"), f(a, "bottom"), f(b, "bottom")], os.path.join(FINAL, "compare_4_vs_4s_%s_top_bottom.png" % tag), vertical=True)
        side_by_side([f(a, "closeup_gap_top"), f(b, "closeup_gap_top")], os.path.join(FINAL, "compare_4_vs_4s_%s_gap_top.png" % tag))
        side_by_side([f(a, "closeup_gap_side"), f(b, "closeup_gap_side")], os.path.join(FINAL, "compare_4_vs_4s_%s_gap_side.png" % tag))
    side_by_side([f(c, "34_front") for c in ALL], os.path.join(FINAL, "compare_all_34_front.png"))
    side_by_side([f(c, "34_back") for c in ALL], os.path.join(FINAL, "compare_all_34_back.png"))


def do_export():
    res = {}
    for c in ALL:
        p = os.path.join(MODEL_DIR, c + ".usdz")
        size = export_usdz(c, p)
        i = inspect_usdz(p)
        names = sorted(k.split("/")[2] for k in i["meshes"])
        res[c] = {"size": size, "up": i["up"], "mpu": i["mpu"], "default": i["default"], "total": i["total"], "nodes": names,
                  "display": i["meshes"].get("/root/display/display"), "materials": sorted(i["materials"])}
        print("EXPORT", c, json.dumps(res[c])); sys.stdout.flush()
    json.dump(res, open(os.path.join(SCRATCH, "ip4_export_check.json"), "w"), indent=1)


def do_blend():
    for model, fn in (("4", "iphone4.blend"), ("4s", "iphone4s.blend")):
        r = save_blend(model, os.path.join(MODEL_DIR, fn), SCRATCH)
        print("BLEND", fn, json.dumps(r)); sys.stdout.flush()


if stage == "views":
    cols = ALL if argv[1] == "all" else argv[1].split(",")
    names = None if argv[2] == "all" else argv[2].split(",")
    do_views(cols, names, float(argv[3]) if len(argv) > 3 else 1.0, int(argv[4]) if len(argv) > 4 else 160)
elif stage == "swatch":
    print("SWATCH", swatch_sheet(os.path.join(FINAL, "swatches.png")))
elif stage == "compare":
    do_compare()
elif stage == "export":
    do_export()
elif stage == "blend":
    do_blend()
elif stage == "all":
    do_views(ALL, None, 1.0, 160)
    do_compare()
    print("SWATCH", swatch_sheet(os.path.join(FINAL, "swatches.png")))
    do_export()
    do_blend()
print("DONE %.0fs" % (time.time() - t0))
