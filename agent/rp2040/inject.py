# PlatformIO pre-script: compiles and links the malgrind Cortex-M/RP2040 agent into a PlatformIO
# raspberrypi project without touching the user's source files.
# Environment variables passed by malgrind (falling back to sibling ../../core and ../../platforms
# so both repository and packaged app resource layouts work identically):
#   MALGRIND_AGENT_DIR           directory containing this script and autostart.cpp (agent/rp2040)
#   MALGRIND_CORE_DIR            directory containing core/include and core/src
#   MALGRIND_PLATFORMS_DIR       directory containing platforms/cortexm
#   MALGRIND_RATE_HZ             optional sampling frequency in Hz (default 997)
#   MALGRIND_START_SAMPLING      1 to start sampling on boot, 0 to start sleeping (default 1)
#   MALGRIND_TELEMETRY_TRANSPORT usb_cdc | uart0 | uart1 (default usb_cdc)
#   MALGRIND_TELEMETRY_BAUD      optional UART baud rate (default 115200)
#   MALGRIND_TELEMETRY_TX_PIN    optional UART TX GPIO pin (default 0 for uart0, 4 for uart1)
#   MALGRIND_TELEMETRY_RX_PIN    optional UART RX GPIO pin (default 1 for uart0, 5 for uart1)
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
    ("MALGRIND_MAX_CORES", "2"),
    ("MALGRIND_TABLE_SIZE", "64"),
    ("MALGRIND_MAX_DEPTH", "2"),
]

rate_hz = os.environ.get("MALGRIND_RATE_HZ", "").strip()
if rate_hz:
    defines.append(("MALGRIND_RATE_HZ", rate_hz))

start_sampling = os.environ.get("MALGRIND_START_SAMPLING", "").strip()
if start_sampling:
    defines.append(("MALGRIND_START_SAMPLING", start_sampling))

transport = os.environ.get("MALGRIND_TELEMETRY_TRANSPORT", "").strip().lower()
if transport == "uart0":
    defines.append(("MALGRIND_RP2040_UART_NUM", "0"))
elif transport == "uart1":
    defines.append(("MALGRIND_RP2040_UART_NUM", "1"))

baud = os.environ.get("MALGRIND_TELEMETRY_BAUD", "").strip()
if baud:
    defines.append(("MALGRIND_RP2040_UART_BAUD", baud))

tx_pin = os.environ.get("MALGRIND_TELEMETRY_TX_PIN", "").strip()
if tx_pin:
    defines.append(("MALGRIND_RP2040_UART_TX_PIN", tx_pin))

rx_pin = os.environ.get("MALGRIND_TELEMETRY_RX_PIN", "").strip()
if rx_pin:
    defines.append(("MALGRIND_RP2040_UART_RX_PIN", rx_pin))

memcheck = os.environ.get("MALGRIND_MEMCHECK", "").strip() == "1"
if memcheck:
    defines.append(("MALGRIND_MEMCHECK", "1"))

sources = [
    ("core", os.path.join(core_dir, "src", "profiler.cpp")),
    ("core", os.path.join(core_dir, "src", "command.cpp")),
    ("cortexm", os.path.join(platforms_dir, "cortexm", "src", "cortexm.cpp")),
    ("rp2040", os.path.join(agent_dir, "autostart.cpp")),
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
    "-Wl,--wrap=isr_systick",
    "-Wl,--wrap=exception_set_exclusive_handler",
    "-Wl,-u,malgrind_rp2040_autostart_link",
]
if memcheck:
    # Wrap reentrant newlib _*_r symbols (not malloc/free, which pico_malloc already wraps).
    linkflags.extend([
        "-Wl,--wrap=_malloc_r",
        "-Wl,--wrap=_calloc_r",
        "-Wl,--wrap=_realloc_r",
        "-Wl,--wrap=_free_r",
    ])

env.Append(LINKFLAGS=linkflags)  # noqa: F821
