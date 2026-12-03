# Defines BUILD_STAMP (UTC build time) for src/main.cpp on every build, so it
# recompiles each time. The pager shows the stamp on its diagnostics screen and
# keys its reset record to it; __DATE__/__TIME__ would stay the same when only
# other files changed, while the code addresses moved.
import time

Import("env")

stamp = time.strftime("%Y%m%d-%H%M%S", time.gmtime())


def stamp_main(env, node):
    defines = list(env.get("CPPDEFINES", [])) + [("BUILD_STAMP", env.StringifyMacro(stamp))]
    return env.Object(node, CPPDEFINES=defines)


env.AddBuildMiddleware(stamp_main, "*/src/main.cpp")
