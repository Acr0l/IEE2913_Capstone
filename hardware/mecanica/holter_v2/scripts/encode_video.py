"""Blender: join one or more PNG frame folders into an H.264 .mp4 (Blender ships its own ffmpeg).

Usage: blender -b --factory-startup --python encode_video.py -- <out.mp4> <fps> <frames_dir> [<frames_dir> ...]
The folders are played one after the other.
"""
import sys
import os
import glob
import bpy

argv = sys.argv[sys.argv.index("--") + 1:]
out, fps, dirs = argv[0], int(argv[1]), argv[2:]
bpy.ops.wm.read_factory_settings(use_empty=True)
sc = bpy.context.scene
se = sc.sequence_editor_create()
strips = se.strips if hasattr(se, "strips") else se.sequences
frame = 1
size = None
for k, d in enumerate(dirs):
    files = sorted(glob.glob(os.path.join(d, "*.png")))
    assert files, "sin cuadros en " + d
    if size is None:
        im = bpy.data.images.load(files[0])
        size = tuple(im.size)
    st = strips.new_image("clip%d" % k, files[0], 1, frame)
    for f in files[1:]:
        st.elements.append(os.path.basename(f))
    frame += len(files)
r = sc.render
r.resolution_x, r.resolution_y = size
r.resolution_percentage = 100
r.fps = fps
sc.frame_start, sc.frame_end = 1, frame - 1
sc.view_settings.view_transform = "Standard"         # the frames are already display-referred
try:
    r.image_settings.media_type = "VIDEO"
except Exception:
    pass
r.image_settings.file_format = "FFMPEG"
r.ffmpeg.format = "MPEG4"
r.ffmpeg.codec = "H264"
r.ffmpeg.constant_rate_factor = "HIGH"
r.ffmpeg.ffmpeg_preset = "GOOD"
r.ffmpeg.gopsize = 12
r.ffmpeg.audio_codec = "NONE"
r.use_file_extension = False
r.filepath = out
bpy.ops.render.render(animation=True)
print("VIDEO OK", out, frame - 1, "cuadros", size)
