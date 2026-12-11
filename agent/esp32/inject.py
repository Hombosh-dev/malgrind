# PlatformIO pre-script: adds the malgrind agent component to an ESP-IDF project without touching the project's files.
# The caller (malgrind) passes the paths in the environment:
#   MALGRIND_AGENT_DIR  directory holding the `malgrind` IDF component (this file's directory)
#   MALGRIND_SDKCONFIG  sdkconfig the build reads and writes (the user's one plus sdkconfig.agent, in .pio/malgrind)
Import("env")  # noqa: F821  (provided by SCons)
import os
import shlex

board = env.BoardConfig()  # noqa: F821
components = [os.environ["MALGRIND_AGENT_DIR"]]
# The IDF builder passes the project's own src_dir as an extra component; our setting would replace its list, so repeat it.
src_dir, project_dir = env.subst("$PROJECT_SRC_DIR"), env.subst("$PROJECT_DIR")  # noqa: F821
if src_dir != os.path.join(project_dir, "main"):
    components.append(src_dir)
# PlatformIO splits build.cmake_extra_args like a POSIX shell: that eats the backslashes of Windows paths
# (C:\malgrind\agent-src -> C:malgrindagent-src) and cuts the value at a space (C:\Program Files).
# Forward slashes are fine for CMake and Windows; shlex.quote keeps the value in one piece.
dirs = ";".join(c.replace("\\", "/") for c in components)
board.update("build.cmake_extra_args", shlex.quote("-DEXTRA_COMPONENT_DIRS=" + dirs))
board.update("build.esp-idf.sdkconfig_path", os.environ["MALGRIND_SDKCONFIG"])
