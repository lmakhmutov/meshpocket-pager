# PlatformIO post-build step: turns firmware.hex into firmware.uf2 for
# drag-and-drop flashing through the UF2 bootloader.
Import("env")

import os

UF2_FAMILY_NRF52840 = "0xADA52840"


def make_uf2(source, target, env):
    tool = os.path.join(env.PioPlatform().get_package_dir("framework-arduinoadafruitnrf52"),
                        "tools", "uf2conv", "uf2conv.py")
    hex_path = target[0].get_abspath()
    uf2_path = os.path.splitext(hex_path)[0] + ".uf2"
    env.Execute(env.VerboseAction(
        '"$PYTHONEXE" -W ignore "%s" -c -f %s -o "%s" "%s"' % (tool, UF2_FAMILY_NRF52840, uf2_path, hex_path),
        "Building %s" % uf2_path))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.hex", make_uf2)
