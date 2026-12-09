# PlatformIO pre-script: compiles and links the malgrind Cortex-M/STM32 agent into a PlatformIO
# ststm32 project without touching the user's source files.
# Environment variables passed by malgrind (falling back to sibling ../../core and ../../platforms
# so both repository and packaged app resource layouts work identically):
#   MALGRIND_AGENT_DIR           directory containing this script and autostart.cpp (agent/stm32)
#   MALGRIND_CORE_DIR            directory containing core/include and core/src
#   MALGRIND_PLATFORMS_DIR       directory containing platforms/cortexm
#   MALGRIND_RATE_HZ             optional sampling frequency in Hz (default 997)
#   MALGRIND_START_SAMPLING      1 to start sampling on boot, 0 to start sleeping (default 1)
#   MALGRIND_TELEMETRY_TRANSPORT auto | usart1..usart6 | lpuart1 (default auto)
#   MALGRIND_TELEMETRY_BAUD      optional telemetry baud rate (default 115200)
Import("env")  # noqa: F821  (provided by SCons)
import os

fallback_agent_dir = (
    os.path.dirname(os.path.abspath(__file__)) if "__file__" in globals() else os.getcwd()
)
agent_dir = os.path.abspath(os.environ.get("MALGRIND_AGENT_DIR") or fallback_agent_dir)
root_dir = os.path.abspath(os.path.join(agent_dir, "..", ".."))
core_dir = os.path.abspath(os.environ.get("MALGRIND_CORE_DIR") or os.path.join(root_dir, "core"))
platforms_dir = os.path.abspath(
    os.environ.get("MALGRIND_PLATFORMS_DIR") or os.path.join(root_dir, "platforms")
)

# The agent's flags travel in a per-object CXXCOM override, not an env.Clone(): this pre: script runs
# before the platform script picks the toolchain (CC/CXX, -mcpu, framework paths), so a clone would
# compile for the host. The override only appends to the CXXCOM *template*, so $CXX/$CXXFLAGS/$CCFLAGS
# still resolve at build time; -std=gnu++20 comes last and applies ONLY to malgrind sources.
def quoted(path):
    return '"%s"' % path.replace("\\", "/")


defines = [
    ("MALGRIND_MAX_CORES", "1"),
    ("MALGRIND_TABLE_SIZE", "64"),
    ("MALGRIND_MAX_DEPTH", "2"),
]

rate_hz = os.environ.get("MALGRIND_RATE_HZ", "").strip()
if rate_hz:
    defines.append(("MALGRIND_RATE_HZ", rate_hz))

start_sampling = os.environ.get("MALGRIND_START_SAMPLING", "").strip()
if start_sampling:
    defines.append(("MALGRIND_START_SAMPLING", start_sampling))

transport_map = {
    "usart1": ("huart1", "Serial1"),
    "usart2": ("huart2", "Serial2"),
    "usart3": ("huart3", "Serial3"),
    "usart4": ("huart4", "Serial4"),
    "usart5": ("huart5", "Serial5"),
    "usart6": ("huart6", "Serial6"),
    "lpuart1": ("hlpuart1", "SerialLP1"),
}
transport = os.environ.get("MALGRIND_TELEMETRY_TRANSPORT", "").strip().lower()
if transport in transport_map:
    hal_handle, arduino_serial = transport_map[transport]
    defines.append(("MALGRIND_STM32_UART_HANDLE", hal_handle))
    defines.append(("MALGRIND_STM32_ARDUINO_SERIAL", arduino_serial))

baud = os.environ.get("MALGRIND_TELEMETRY_BAUD", "").strip()
if baud:
    defines.append(("MALGRIND_TELEMETRY_BAUD", baud))

memcheck = os.environ.get("MALGRIND_MEMCHECK", "").strip() == "1"
if memcheck:
    defines.append(("MALGRIND_MEMCHECK", "1"))

sources = [
    ("core", os.path.join(core_dir, "src", "profiler.cpp")),
    ("core", os.path.join(core_dir, "src", "command.cpp")),
    ("cortexm", os.path.join(platforms_dir, "cortexm", "src", "cortexm.cpp")),
    ("stm32", os.path.join(agent_dir, "autostart.cpp")),
]
if memcheck:
    sources.extend([
        ("core", os.path.join(core_dir, "src", "events.cpp")),
        ("core", os.path.join(core_dir, "src", "leakscan.cpp")),
    ])

agent_flags = ["-std=gnu++20"]
agent_flags += ["-I" + quoted(d) for d in (os.path.join(core_dir, "include"), os.path.join(platforms_dir, "cortexm", "include"))]
agent_flags += ["-D%s=%s" % d for d in defines]
cxxcom = "$CXXCOM " + " ".join(agent_flags)

objs = []
for subdir, src_path in sources:
    obj_name = os.path.splitext(os.path.basename(src_path))[0] + ".o"
    obj_path = os.path.join("$BUILD_DIR", "malgrind", subdir, obj_name)
    objs.append(env.Object(obj_path, src_path, CXXCOM=cxxcom))  # noqa: F821

env.Append(PIOBUILDFILES=objs)  # noqa: F821

linkflags = [
    "-Wl,--wrap=SysTick_Handler",
    "-Wl,-u,malgrind_stm32_autostart_link",
]
if memcheck:
    linkflags.extend([
        "-Wl,--wrap=_malloc_r",
        "-Wl,--wrap=_calloc_r",
        "-Wl,--wrap=_realloc_r",
        "-Wl,--wrap=_free_r",
    ])

env.Append(LINKFLAGS=linkflags)  # noqa: F821
