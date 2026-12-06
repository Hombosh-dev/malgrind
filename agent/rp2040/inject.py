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

# Clone the build environment so -std=gnu++20 and compact RAM defines apply ONLY to malgrind sources.
malgrind_env = env.Clone()  # noqa: F821
cxxflags = [f for f in malgrind_env.get("CXXFLAGS", []) if not str(f).startswith("-std=")]
cxxflags.append("-std=gnu++20")
malgrind_env.Replace(CXXFLAGS=cxxflags)

malgrind_env.AppendUnique(
    CPPPATH=[
        os.path.join(core_dir, "include"),
        os.path.join(platforms_dir, "cortexm", "include"),
    ]
)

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

malgrind_env.AppendUnique(CPPDEFINES=defines)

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

objs = []
for subdir, src_path in sources:
    obj_name = os.path.splitext(os.path.basename(src_path))[0] + ".o"
    obj_path = os.path.join("$BUILD_DIR", "malgrind", subdir, obj_name)
    objs.append(malgrind_env.Object(obj_path, src_path))

env.Append(PIOBUILDFILES=objs)  # noqa: F821

linkflags = [
    "-Wl,--wrap=isr_systick",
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
