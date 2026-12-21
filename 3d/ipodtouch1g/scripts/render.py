# Renders the check views of ipodtouch1g.blend into final/ (the .blend is not saved back).
# Run: blender -b ../ipodtouch1g.blend --python render.py [-- view ...]      (from scripts/)
# Lighting: Blender's bundled studio-light HDRI plus, for the views of the mirror back, soft panels; used only here.
# The display gets a pale test colour so the active area shows; in the shipped files it is the dark LCD the app textures.
import bpy, os, sys, glob, math
from mathutils import Vector

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "final")
U = 1 / 23.70
scene = bpy.context.scene
only = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []

hdri = glob.glob(os.path.join(bpy.utils.resource_path('LOCAL'), "datafiles", "studiolights", "world", "interior.exr"))[0]
w = bpy.data.worlds.new("RenderWorld"); w.use_nodes = True; nt = w.node_tree
bg = nt.nodes["Background"]; out = nt.nodes["World Output"]
env = nt.nodes.new("ShaderNodeTexEnvironment"); env.image = bpy.data.images.load(hdri)
flat = nt.nodes.new("ShaderNodeBackground"); flat.inputs[0].default_value = (0.82, 0.83, 0.85, 1)
mix = nt.nodes.new("ShaderNodeMixShader"); lp = nt.nodes.new("ShaderNodeLightPath")
sat = nt.nodes.new("ShaderNodeHueSaturation"); sat.inputs["Saturation"].default_value = 0.2   # neutral reflections
nt.links.new(env.outputs[0], sat.inputs["Color"]); nt.links.new(sat.outputs[0], bg.inputs[0]); bg.inputs[1].default_value = 1.3
nt.links.new(lp.outputs["Is Camera Ray"], mix.inputs[0])
nt.links.new(bg.outputs[0], mix.inputs[1]); nt.links.new(flat.outputs[0], mix.inputs[2])
nt.links.new(mix.outputs[0], out.inputs[0])
scene.world = w

d = bpy.data.materials["Display"].node_tree.nodes["Principled BSDF"]
d.inputs["Emission Color"].default_value = (0.25, 0.32, 0.45, 1); d.inputs["Emission Strength"].default_value = 0.6

scene.render.engine = 'CYCLES'
scene.cycles.samples = 96; scene.cycles.use_denoising = True
scene.render.image_settings.file_format = 'PNG'
scene.render.resolution_percentage = 100
scene.view_settings.view_transform = 'Standard'

cam = bpy.data.objects.new("RenderCam", bpy.data.cameras.new("RenderCam")); scene.collection.objects.link(cam)
scene.camera = cam

def shot(name, eye_mm, target_mm=(0, 0, 0), ortho_mm=None, lens=70, res=(1200, 1600), up='Y', light=1.3):
    if only and name not in only: return
    bg.inputs[1].default_value = light          # dimmer where a face looks straight at the lamps (black key)
    eye, tgt = Vector(eye_mm) * U, Vector(target_mm) * U
    cam.location = eye
    cam.rotation_euler = (tgt - eye).to_track_quat('-Z', up).to_euler()
    cam.data.type = 'ORTHO' if ortho_mm else 'PERSP'
    if ortho_mm: cam.data.ortho_scale = ortho_mm * U
    cam.data.lens = lens; cam.data.clip_start = 0.01; cam.data.clip_end = 100
    scene.render.resolution_x, scene.render.resolution_y = res
    scene.render.filepath = os.path.join(OUT, name + ".png")
    bpy.ops.render.render(write_still=True)

shot("front", (0, -400, 0), ortho_mm=120)
shot("back", (0, 400, 0), ortho_mm=120)
shot("left", (-400, 0, 0), ortho_mm=120, res=(400, 1600))
shot("right", (400, 0, 0), ortho_mm=120, res=(400, 1600))
# top: front face towards the bottom of the picture; bottom: front face towards the top (as on the drawing)
shot("top", (0, 0, 400), ortho_mm=68, res=(1600, 320), light=0.35)
shot("bottom", (0, 0, -400), ortho_mm=68, res=(1600, 320))
shot("three_quarter_front", (-170, -300, 120), lens=85)
shot("three_quarter_back", (170, 300, 120), lens=85)
shot("closeup_back_artwork", (14, 190, -8), (0, 4, -14), lens=85, res=(1200, 1600))
shot("closeup_back_small_print", (6, 100, -55), (0, 4, -39), lens=85, res=(1600, 900))
shot("closeup_bottom_ports", (20, -55, -135), (3, 0, -53), lens=70, res=(1600, 900))
shot("closeup_top_antenna", (40, 95, 135), (6, 1, 49), lens=75, res=(1600, 1100))
shot("closeup_home_button", (-25, -60, -75), (0, -4, -44), lens=60, res=(1400, 1000))
shot("closeup_sleep_key", (-75, 45, 115), (-16, 0, 54), lens=85, res=(1400, 1000), light=0.35)
