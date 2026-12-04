# scribbler_instant: the loader of the scribbler emulator's Instant tweaks (an opt-in speed-up,
# less faithful than the printer; scribbler puts these files into an EMULATED printer's Klipper
# only while one of the tweaks is on, and takes them out when they are off). Written for
# scribbler (github.com/destinal/scribbler).
#
# Klipper keeps an extra's module loaded across RESTART; this loader stays the same and loads the
# implementation, scribbler_instant_impl.py beside it, anew at each Klipper start.
import importlib


def load_config(config):
    name = __name__.rsplit(".", 1)[0] + ".scribbler_instant_impl"
    impl = importlib.import_module(name)
    try:
        reload_module = importlib.reload
    except AttributeError:
        reload_module = reload  # noqa: F821 (Python 2)
    impl = reload_module(impl)
    return impl.load_config(config)
