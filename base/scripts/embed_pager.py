# PlatformIO pre-build step: puts the pager firmware next to the base
# sources so it is embedded in the base image and served at /pager.uf2.
# Build meshpocket first; without it an empty file is embedded and the web
# page says the pager firmware is missing.
Import("env")

import os
import shutil

project = env.subst("$PROJECT_DIR")
src = os.path.join(project, "..", "meshpocket", ".pio", "build", "meshpocket", "firmware.uf2")
dst_dir = os.path.join(project, "embed")
dst = os.path.join(dst_dir, "pager.uf2")
os.makedirs(dst_dir, exist_ok=True)
if os.path.isfile(src):
    shutil.copyfile(src, dst)
    print("Embedding pager firmware %s (%d bytes)" % (src, os.path.getsize(dst)))
else:
    open(dst, "wb").close()
    print("WARNING: %s not found, embedding an empty pager firmware" % src)
