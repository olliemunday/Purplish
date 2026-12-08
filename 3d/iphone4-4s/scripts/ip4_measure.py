# Measures the exported usdz files with pxr and prints each node's bounds in brief coordinates (mm):
# x from the volume-side edge, y from the top end, z from the back face.  Blender -b --python ip4_measure.py
import os, json
from pxr import Usd, UsdGeom
MODEL_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
U = 23.71; W, H, D = 58.55, 115.15, 9.34
for c in ("iphone4_black", "iphone4_white", "iphone4s_black", "iphone4s_white"):
    st = Usd.Stage.Open(os.path.join(MODEL_DIR, c + ".usdz"))
    bb = UsdGeom.BBoxCache(Usd.TimeCode.Default(), [UsdGeom.Tokens.default_])
    r = bb.ComputeWorldBound(st.GetPseudoRoot()).ComputeAlignedRange()
    mn, mx = r.GetMin(), r.GetMax()
    print("==", c, "up", UsdGeom.GetStageUpAxis(st), "mpu", UsdGeom.GetStageMetersPerUnit(st), "default", st.GetDefaultPrim().GetPath(),
          "size mm %.2f x %.2f x %.2f" % ((mx[0] - mn[0]) * U, (mx[2] - mn[2]) * U, (mx[1] - mn[1]) * U))
    for p in st.Traverse():
        if p.GetTypeName() != "Mesh": continue
        r = bb.ComputeWorldBound(p).ComputeAlignedRange(); a, b = r.GetMin(), r.GetMax()
        x0, x1 = a[0] * U + W / 2, b[0] * U + W / 2
        y0, y1 = H / 2 - b[2] * U, H / 2 - a[2] * U
        z0, z1 = D / 2 - b[1] * U, D / 2 - a[1] * U
        print("  %-18s x %6.2f..%6.2f (c %6.2f, w %5.2f)  y %6.2f..%6.2f (c %6.2f, h %5.2f)  z %5.2f..%5.2f" %
              (p.GetName(), x0, x1, (x0 + x1) / 2, x1 - x0, y0, y1, (y0 + y1) / 2, y1 - y0, z0, z1))
