import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components.esp32 import add_idf_component, idf_version
from esphome.const import CONF_ID, CONF_NAME, CONF_PORT
from esphome.core import CORE

CODEOWNERS = []
DEPENDENCIES = []

CONF_VBUS_PIN = "vbus_pin"
CONF_USB_AUDIO = "usb_audio"
CONF_AIRPLAY = "airplay"
CONF_AIRPRINT = "airprint"
CONF_KEY_FILE = "key_file"

usbip_ns = cg.esphome_ns.namespace("usbip")
USBIPComponent = usbip_ns.class_("USBIPComponent", cg.Component)

# The ALAC decoder also contains standalone C sources. Exclude unused sources
# during generation so plain USB/IP builds don't compile the optional stacks.
_AIRPLAY_FILES = (
    "ALACAudioTypes.h", "ALACBitUtilities.c", "ALACBitUtilities.h",
    "ALACDecoder.cpp", "ALACDecoder.h", "EndianPortable.c", "EndianPortable.h",
    "ag_dec.c", "aglib.h", "dp_dec.c", "dplib.h", "matrix_dec.c", "matrixlib.h",
    "airplay.cpp", "airplay.h", "alac_wrap.cpp", "alac_wrap.h", "pcm_ring.h",
    "raop.cpp", "raop.h", "uac_parse.cpp", "uac_parse.h", "usb_audio_sink.cpp",
    "usb_audio_sink.h",
)
_AIRPRINT_FILES = (
    "airprint.cpp", "airprint.h", "airprint_ipp.cpp", "airprint_ipp.h",
    "airprint_raster.cpp", "airprint_raster.h", "airprint_http.cpp", "airprint_http.h",
)


def AUTO_LOAD(config=None):
    if config and (config.get(CONF_AIRPRINT) or config.get(CONF_AIRPLAY)):
        return ["mdns"]
    return []


def FILTER_SOURCE_FILES():
    config = CORE.config.get("usbip", {})
    excluded = []
    if not config.get(CONF_AIRPLAY):
        excluded.extend(_AIRPLAY_FILES)
    if not config.get(CONF_AIRPRINT):
        excluded.extend(_AIRPRINT_FILES)
    if not config.get(CONF_AIRPRINT) and not config.get(CONF_AIRPLAY):
        excluded.append("local_usb_control.h")
    return excluded


def _airplay(value):
    if not isinstance(value, dict):
        if not cv.boolean(value):
            return False
        value = {}
    return cv.Schema({
        cv.Optional(CONF_NAME, default=""): cv.string_strict,
        cv.Optional(CONF_KEY_FILE): cv.file_,
    })(value)


def _check_services(config):
    if config[CONF_AIRPRINT] and config[CONF_PORT] == 631:
        raise cv.Invalid("AirPrint uses TCP 631. Choose another USB/IP port.")
    if config[CONF_AIRPLAY] and config[CONF_PORT] == 5000:
        raise cv.Invalid("AirPlay uses TCP 5000. Choose another USB/IP port.")
    return config


CONFIG_SCHEMA = cv.All(
    cv.Schema({
        cv.GenerateID(): cv.declare_id(USBIPComponent),
        cv.Optional(CONF_PORT, default=3240): cv.port,
        # Optional GPIO controlling a USB-A load switch.
        cv.Optional(CONF_VBUS_PIN): cv.int_range(min=0, max=48),
        # The larger periodic FIFO is needed by USB audio and AirPlay.
        cv.Optional(CONF_USB_AUDIO, default=False): cv.boolean,
        cv.Optional(CONF_AIRPLAY, default=False): _airplay,
        cv.Optional(CONF_AIRPRINT, default=False): cv.boolean,
    }).extend(cv.COMPONENT_SCHEMA),
    _check_services,
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_port(config[CONF_PORT]))
    if CONF_VBUS_PIN in config:
        cg.add(var.set_vbus_pin(config[CONF_VBUS_PIN]))
    airplay = config[CONF_AIRPLAY]
    cg.add(var.set_usb_audio(config[CONF_USB_AUDIO] or bool(airplay)))
    if airplay:
        cg.add_define("USE_USBIP_AIRPLAY")
        cg.add(var.set_airplay(airplay[CONF_NAME]))
        if CONF_KEY_FILE in airplay:
            # The assembler reads the local file. Invalidate the cached object
            # on replacement without putting key contents into generated code.
            key = airplay[CONF_KEY_FILE].resolve()
            cg.add_define("AIRUSB_RAOP_KEY_FILE", str(key))
            cg.add_define("AIRUSB_RAOP_KEY_MTIME", str(key.stat().st_mtime_ns))
    if config[CONF_AIRPRINT]:
        cg.add_define("USE_USBIP_AIRPRINT")
    # ESP-IDF 6 moved the USB host library to an external component (local addition)
    if idf_version() >= cv.Version(6, 0, 0):
        add_idf_component(name="espressif/usb", ref="1.6.1")
    cg.add_build_flag("-DCONFIG_USB_OTG_SUPPORTED=1")
