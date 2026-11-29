# PlatformIO post-build step: merges bootloader, partition table, boot_app0
# and the app into firmware-merged.bin, flashable at 0x0 from a browser.
# The flash mode/frequency/size stay as the bootloader was built (QIO on
# this board).
Import("env")

import os


def merge(source, target, env):
    build = env.subst("$BUILD_DIR")
    boot_app0 = os.path.join(env.PioPlatform().get_package_dir("framework-arduinoespressif32"),
                             "tools", "partitions", "boot_app0.bin")
    out = os.path.join(build, "firmware-merged.bin")
    env.Execute(env.VerboseAction(
        '"$PYTHONEXE" "$OBJCOPY" --chip esp32s3 merge_bin -o "%s" --flash_mode keep --flash_freq keep '
        '--flash_size keep 0x0 "%s" 0x8000 "%s" 0xe000 "%s" 0x10000 "%s"'
        % (out, os.path.join(build, "bootloader.bin"), os.path.join(build, "partitions.bin"), boot_app0,
           target[0].get_abspath()),
        "Building %s" % out))


env.AddPostAction("$BUILD_DIR/${PROGNAME}.bin", merge)
