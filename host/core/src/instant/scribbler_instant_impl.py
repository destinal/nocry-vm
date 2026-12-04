# scribbler_instant_impl: the Instant tweaks of the scribbler emulator ("Instant input shaping",
# "Instant bed mesh"), loaded by scribbler_instant.py (which reloads it at each Klipper start, so
# that a new version needs no restart of Klipper's process).
#
# Written for scribbler (github.com/destinal/scribbler) from Klipper's documented command
# interface; it is put into an EMULATED printer's Klipper only while the tweak is on (an opt-in
# setting, less faithful than the printer), and taken out again when it is switched off.
#
# What it does: SHAPER_CALIBRATE and TEST_RESONANCES run as the printer's own Klipper runs them
# (its own command, its own macros, saving and screens), except for the two slow parts, which
# are replaced by what they gave when this emulated printer was measured for real:
#   - the shaking sweep with the accelerometer streaming (the resonance tester's _run_test):
#     the toolhead still goes to the test point, the sweep's console lines are given, and the
#     measured spectra (the firmware's own CalibrationData) are returned;
#   - the analysis (ShaperCalibrate.find_best_shaper): its console lines and the fitted shapers
#     as they came.
# Everything else - the "Recommended shaper" line, the CSV files, input_shaper applied, the
# values staged for SAVE_CONFIG - is the firmware's own code working on those results.
# A call that was not measured that way (another axis set, test point, frequency range, other
# shapers, another firmware or configuration) runs for real. ACCELEROMETER_QUERY and
# MEASURE_AXES_NOISE are not touched.
#
# Config: [scribbler_instant]
#   shaper: replay | record | off    (record: run for real and keep what the slow parts gave,
#                                     in /tmp/scribbler_instant_record.jsonl - for scribbler's
#                                     makers, to measure a model once)
#   data: path of the recorded results (default: scribbler_instant.json beside this file)
# scribbler puts this file, its scribbler_instant.json and scribbler_instant.cfg into Klipper's
# klippy/extras, and two lines into printer.cfg: a comment and [include <that folder>/
# scribbler_instant*.cfg] - a pattern, so that Klipper starts as before once the folder has lost
# them (a firmware update, a factory reset).
import base64, hashlib, json, logging, os, sys

RECORD_FILE = "/tmp/scribbler_instant_record.jsonl"
# what this Klipper loaded, for scribbler to compare with what it wants (gone when Klipper
# restarts or stops)
STATE_FILE = "/tmp/scribbler_instant.state"
# parameters that do not change the sweep (only the analysis or the files' names)
NOT_SWEEP = ("NAME", "MAX_SMOOTHING", "OUTPUT", "SHAPER_TYPES", "AXIS", "CHIPS")


def _b64(arr, np):
    a = np.asarray(arr, dtype="<f8")
    raw = a.tobytes() if hasattr(a, "tobytes") else a.tostring()
    return base64.b64encode(raw).decode("ascii")


def _unb64(text, np):
    return np.frombuffer(base64.b64decode(text), dtype="<f8").astype(float)


def _file_sum(mod):
    path = getattr(mod, "__file__", "") or ""
    if path.endswith((".pyc", ".pyo")) and os.path.exists(path[:-1]):
        path = path[:-1]
    try:
        with open(path, "rb") as f:
            return hashlib.sha1(f.read()).hexdigest()[:12]
    except (IOError, OSError):
        return "?"


def _bind(func, args, kwargs):
    """The arguments of a call by name (the firmwares' signatures differ)."""
    try:
        import inspect
        if hasattr(inspect, "signature"):
            b = inspect.signature(func).bind(*args, **kwargs)
            out = dict(b.arguments)
            for k, v in list(out.items()):
                if isinstance(v, dict) and k == "kwargs":
                    out.pop(k)
                    out.update(v)
            return out
        return inspect.getcallargs(func, *args, **kwargs)
    except Exception:
        return None


def _plain(v):
    """A value as it goes into a key: numbers rounded, names as text."""
    if v is None or isinstance(v, bool):
        return v
    if isinstance(v, (int, float)):
        return round(float(v), 6)
    if isinstance(v, (list, tuple)):
        return [_plain(x) for x in v]
    if isinstance(v, dict):
        return dict((str(k), _plain(x)) for k, x in v.items())
    name = getattr(v, "name", None)
    if isinstance(name, str):
        return name
    return str(v)


def _key(d):
    return json.dumps(d, sort_keys=True)


class ScribblerInstant:
    def __init__(self, config):
        self.printer = config.get_printer()
        self.mode = config.get("shaper", "off").strip().lower()
        self.mesh_mode = config.get("bed_mesh", "off").strip().lower()
        self.meshes = []
        self.mesh_replayed = 0
        self.defined = {}
        self._force = None
        # Klipper's output while a slow part runs for real (record mode), as the console gets it
        self._capture = None
        self.printer.lookup_object("gcode").register_output_handler(self._output)
        here = os.path.dirname(os.path.abspath(__file__))
        self.data_path = config.get("data", os.path.join(here, "scribbler_instant.json"))
        self.sweeps = []
        self.analyses = []
        self.replayed = 0
        self.real = 0
        self.last = ""
        self.fp = None
        self.printer.register_event_handler("klippy:connect", self._connect)
        self.printer.register_event_handler("klippy:disconnect", self._disconnect)
        self._say_loaded(here)

    def _output(self, msg):
        if self._capture is not None:
            self._capture.append(msg)

    def _say(self, rec, lines, gcmd=None, logger=None):
        """Lines as they were given: Klipper's raw output (recorded so), else as gcmd's or the
        logger's."""
        if rec.get("raw"):
            gcode = self.printer.lookup_object("gcode")
            for ln in lines:
                gcode.respond_raw(ln)
        elif logger is not None:
            for ln in lines:
                logger(ln)
        elif gcmd is not None:
            for ln in lines:
                gcmd.respond_info(ln)

    def _say_loaded(self, here):
        def sha(path):
            try:
                with open(path, "rb") as f:
                    return hashlib.sha256(f.read()).hexdigest()[:12]
            except (IOError, OSError):
                return "none"
        try:
            with open(STATE_FILE, "w") as f:
                f.write("shaper=%s bed_mesh=%s data=%s code=%s\n" % (self.mode, self.mesh_mode, sha(self.data_path),
                                                       sha(os.path.join(here, "scribbler_instant_impl.py"))))
        except (IOError, OSError):
            pass

    def _disconnect(self):
        # (Klipper restarts in the same process: its classes stay as patched unless put back)
        sc = getattr(self, "sc", None)
        if sc is not None and getattr(sc.ShaperCalibrate.find_best_shaper, "_scribbler", False):
            sc.ShaperCalibrate.find_best_shaper = sc.ShaperCalibrate.find_best_shaper._scribbler_orig
        try:
            os.remove(STATE_FILE)
        except OSError:
            pass

    # ---- set-up

    def _load(self):
        try:
            with open(self.data_path) as f:
                data = json.load(f)
        except (IOError, OSError, ValueError) as e:
            logging.info("scribbler_instant: no recorded results (%s)", e)
            return
        self.meshes = [r for r in data.get("bed_mesh", []) if r.get("kind") == "mesh"]
        for r in data.get("shaper", []):
            if r.get("kind") == "sweep":
                self.sweeps.append(r)
            elif r.get("kind") == "analysis":
                self.analyses.append(r)

    def _connect(self):
        if self.mode == "replay" or self.mesh_mode == "replay":
            self._load()
        self._connect_shaper()
        self._connect_mesh()

    def _connect_shaper(self):
        if self.mode not in ("replay", "record"):
            return
        rt = self.printer.lookup_object("resonance_tester", None)
        if rt is None or not hasattr(rt, "_run_test"):
            logging.info("scribbler_instant: no resonance tester to speed up")
            return
        mod = sys.modules.get(type(rt).__module__)
        sc = getattr(mod, "shaper_calibrate", None)
        if sc is None or not hasattr(sc, "ShaperCalibrate"):
            logging.info("scribbler_instant: the firmware's shaper_calibrate not found")
            return
        self.rt, self.sc = rt, sc
        configfile = self.printer.lookup_object("configfile")
        settings = configfile.get_status(None).get("settings", {})
        # what the results depend on besides the printer itself: the firmware's code and its
        # resonance tester's configuration
        self.fp = {"code": _file_sum(mod) + "-" + _file_sum(sc),
                   "config": _plain(settings.get("resonance_tester", {}))}
        orig_run = rt._run_test
        self.orig_run = orig_run

        def run_test(*args, **kwargs):
            return self._run_test(orig_run, args, kwargs)
        rt._run_test = run_test
        cls = sc.ShaperCalibrate
        orig_fit = cls.find_best_shaper
        if getattr(orig_fit, "_scribbler", False):
            orig_fit = orig_fit._scribbler_orig
        me = self

        def find_best_shaper(helper, *args, **kwargs):
            return me._find_best_shaper(orig_fit, helper, args, kwargs)
        find_best_shaper._scribbler = True
        find_best_shaper._scribbler_orig = orig_fit
        cls.find_best_shaper = find_best_shaper
        logging.info("scribbler_instant: shaper %s, %d recorded sweeps, %d analyses (code %s)",
                     self.mode, len(self.sweeps), len(self.analyses), self.fp["code"])

    # ---- the sweep

    def _sweep_key(self, a):
        gcmd = a.get("gcmd")
        try:
            params = dict((k.upper(), str(v).strip().lower()) for k, v in gcmd.get_command_parameters().items()
                          if k.upper() not in NOT_SWEEP)
        except Exception:
            params = {}
        chips = a.get("accel_chips")
        return {"params": params, "point": _plain(a.get("test_point")),
                "chips": [_plain(c) for c in chips] if chips else None}

    def _run_test(self, orig, args, kwargs):
        a = _bind(orig, args, kwargs)
        if a is None or a.get("helper") is None or a.get("raw_name_suffix") is not None:
            self.real += 1
            return orig(*args, **kwargs)
        axes = list(a.get("axes") or [])
        names = [ax.get_name() for ax in axes]
        key = self._sweep_key(a)
        if self.mode == "record":
            return self._record_sweep(orig, args, kwargs, a, axes, names, key)
        found = self._find_sweep(key, names)
        if found is None:
            logging.info("scribbler_instant: sweep %s %s not recorded: run for real", names, _key(key))
            self.real += 1
            return orig(*args, **kwargs)
        rec, lines = found
        return self._replay_sweep(a, axes, rec, lines)

    def _find_sweep(self, key, names):
        for rec in self.sweeps:
            if rec.get("fp") != self.fp or rec.get("key") != json.loads(_key(key)):
                continue
            have = rec.get("axes", [])
            if have == names:
                return rec, rec.get("lines", [])
            if len(names) == 1 and names[0] in have and len(have) > 1:
                # one axis of a sweep of several: the lines before the first "Testing axis"
                # and that axis's own
                lines, part, cur = [], [], None
                for ln in rec.get("lines", []):
                    t = ln[3:] if ln.startswith("// ") else ln
                    if t.startswith("Testing axis "):
                        cur = t[len("Testing axis "):].strip()
                        continue
                    if cur is None or cur == names[0]:
                        lines.append(ln)
                return rec, lines
        return None

    def _record_sweep(self, orig, args, kwargs, a, axes, names, key):
        lines = []
        self._capture = lines
        try:
            out = orig(*args, **kwargs)
        finally:
            self._capture = None
        np = self._numpy()
        rec = {"kind": "sweep", "fp": self.fp, "key": json.loads(_key(key)), "axes": names, "lines": lines, "raw": True, "data": {}}
        rec["id"] = hashlib.sha1(_key([self.fp, rec["key"], names]).encode()).hexdigest()[:12]
        for ax in axes:
            d = out.get(ax)
            if d is None:
                continue
            rec["data"][ax.get_name()] = dict((f, _b64(getattr(d, f), np)) for f in ("freq_bins", "psd_sum", "psd_x", "psd_y", "psd_z"))
            rec["data"][ax.get_name()]["data_sets"] = getattr(d, "data_sets", 1)
            d._scribbler_rec = (rec["id"], ax.get_name())
        self._write(rec)
        return out

    def _replay_sweep(self, a, axes, rec, lines):
        gcmd = a["gcmd"]
        rt = self.rt
        # the test's own parameters, read as the firmware reads them (they are checked there)
        test = getattr(rt, "test", None) or getattr(rt, "generator", None)
        if test is not None and hasattr(test, "prepare_test"):
            try:
                test.prepare_test(gcmd)
            except TypeError:
                pass
        toolhead = self.printer.lookup_object("toolhead")
        point = a.get("test_point")
        points = [point] if point else None
        if points is None:
            if test is not None and hasattr(test, "get_start_test_points"):
                points = test.get_start_test_points()
            else:
                points = getattr(rt, "probe_points", None) or []
        speed = getattr(rt, "move_speed", 50.)
        for p in points:
            toolhead.manual_move(p, speed)
        toolhead.wait_moves()
        self._say(rec, lines, gcmd=gcmd)
        np = self._numpy()
        out = {}
        for ax in axes:
            d = rec["data"][ax.get_name()]
            arr = [_unb64(d[f], np) for f in ("freq_bins", "psd_sum", "psd_x", "psd_y", "psd_z")]
            data = self.sc.CalibrationData(*arr)
            if hasattr(data, "set_numpy"):
                data.set_numpy(np)
            if hasattr(data, "data_sets"):
                data.data_sets = d.get("data_sets", 1)
            data._scribbler_rec = (rec["id"], ax.get_name())
            out[ax] = data
        self.replayed += 1
        self.last = "sweep %s (%s)" % ("+".join(ax.get_name() for ax in axes), gcmd.get_command())
        logging.info("scribbler_instant: %s replayed, recorded %s", self.last, rec["id"])
        return out

    # ---- the analysis

    def _fit_key(self, a):
        return _plain(dict((k, v) for k, v in a.items() if k not in ("self", "helper", "calibration_data", "logger")))

    def _find_best_shaper(self, orig, helper, args, kwargs):
        a = _bind(orig, (helper,) + tuple(args), kwargs)
        data = (a or {}).get("calibration_data")
        src = getattr(data, "_scribbler_rec", None)
        if a is None or src is None:
            return orig(helper, *args, **kwargs)
        key = self._fit_key(a)
        logger = a.get("logger")
        if self.mode == "record":
            lines = []
            self._capture = lines
            try:
                best, all_shapers = orig(helper, *args, **kwargs)
            finally:
                self._capture = None
            np = self._numpy()
            shapers = []
            for s in all_shapers:
                f = s._asdict() if hasattr(s, "_asdict") else dict(s.__dict__)
                f = dict((k, (_b64(v, np) if k == "vals" else _plain(v))) for k, v in f.items())
                shapers.append(f)
            best_i = [i for i, s in enumerate(all_shapers) if s is best]
            self._write({"kind": "analysis", "fp": self.fp, "sweep": src[0], "axis": src[1], "key": json.loads(_key(key)),
                         "lines": lines, "raw": True, "best": best_i[0] if best_i else None, "shapers": shapers})
            return best, all_shapers
        for r in self.analyses:
            if r.get("fp") == self.fp and r.get("sweep") == src[0] and r.get("axis") == src[1] and r.get("key") == json.loads(_key(key)):
                return self._replay_fit(r, logger)
        logging.info("scribbler_instant: analysis %s not recorded: computed for real", _key(key))
        self.real += 1
        return orig(helper, *args, **kwargs)

    def _replay_fit(self, r, logger):
        np = self._numpy()
        cls = getattr(self.sc, "CalibrationResult", None)
        shapers = []
        for f in r["shapers"]:
            f = dict((k, (_unb64(v, np) if k == "vals" else v)) for k, v in f.items())
            shapers.append(cls(**f))
        self._say(r, r.get("lines", []), logger=logger)
        best = shapers[r["best"]] if r.get("best") is not None else None
        self.replayed += 1
        logging.info("scribbler_instant: analysis of axis %s replayed (best %s %.1f Hz)", r["axis"],
                     getattr(best, "name", "?"), getattr(best, "freq", 0.))
        return best, shapers

    # ---- the bed mesh

    def _connect_mesh(self):
        if self.mesh_mode not in ("replay", "record"):
            return
        bm = self.printer.lookup_object("bed_mesh", None)
        bmc = getattr(bm, "bmc", None)
        helper = getattr(bmc, "probe_helper", None)
        if helper is None:
            helper = getattr(getattr(bmc, "probe_mgr", None), "probe_helper", None)
        if helper is None or not hasattr(helper, "start_probe") or not hasattr(helper, "finalize_callback"):
            logging.info("scribbler_instant: no bed mesh probing to speed up")
            return
        mods = [sys.modules.get(type(helper).__module__), sys.modules.get(type(bmc).__module__)]
        self.mesh_fp = {"code": "-".join(_file_sum(m) for m in mods)}
        self.helper = helper
        orig = helper.start_probe
        me = self

        def start_probe(gcmd, *args, **kwargs):
            return me._start_probe(orig, gcmd, args, kwargs)
        helper.start_probe = start_probe
        gcode = self.printer.lookup_object("gcode")
        if self.mesh_mode == "replay":
            gcode.register_command("SCRIBBLER_MESH_DEFINE", self.cmd_SCRIBBLER_MESH_DEFINE,
                                   desc="scribbler: define a bed mesh without probing (SHAPE=flat|bed NAME=...)")
            gcode.register_command("SCRIBBLER_MESH_LOAD", self.cmd_SCRIBBLER_MESH_LOAD,
                                   desc="scribbler: make a defined bed mesh the active one (NAME=...)")
        logging.info("scribbler_instant: bed_mesh %s, %d recorded meshes (code %s)",
                     self.mesh_mode, len(self.meshes), self.mesh_fp["code"])

    def _points(self):
        h = self.helper
        pts = list(getattr(h, "probe_points", None) or [])
        return [list(p[:2]) for p in pts]

    def _start_probe(self, orig, gcmd, args, kwargs):
        if self._force is not None:
            rec, shape = self._force
            return self._replay_mesh(gcmd, rec, shape)
        if gcmd.get("METHOD", "automatic").lower() != "automatic":
            return orig(gcmd, *args, **kwargs)
        if self.mesh_mode == "record":
            return self._record_mesh(orig, gcmd, args, kwargs)
        rec = self._mesh_record()
        if rec is None:
            logging.info("scribbler_instant: no recorded bed for this firmware: probed for real")
            return orig(gcmd, *args, **kwargs)
        return self._replay_mesh(gcmd, rec, None)

    def _mesh_record(self):
        for r in self.meshes:
            if r.get("fp") == self.mesh_fp:
                return r
        return None

    def _record_mesh(self, orig, gcmd, args, kwargs):
        h = self.helper
        lines = []
        points = self._points()
        cb = h.finalize_callback
        seen = {}

        def finalize(offsets, positions, *a, **k):
            seen["offsets"] = _plain(offsets)
            seen["positions"] = [_plain(list(p)[:3]) for p in positions]
            seen["kind"] = type(positions[0]).__name__ if positions else "list"
            return cb(offsets, positions, *a, **k)
        h.finalize_callback = finalize
        self._capture = lines
        try:
            out = orig(gcmd, *args, **kwargs)
        finally:
            h.finalize_callback = cb
            self._capture = None
        if seen:
            self._write({"kind": "mesh", "fp": self.mesh_fp, "points": _plain(points), "offsets": seen["offsets"],
                         "positions": seen["positions"], "item": seen["kind"], "lines": lines, "raw": True,
                         "use_offsets": bool(getattr(h, "use_offsets", False))})
        return out

    def _surface(self, rec):
        """The recorded bed as a function z(x, y) at the probe's positions: bilinear between the
        recorded grid, flat beyond its edges."""
        pos = rec["positions"]
        xs = sorted(set(round(p[0], 2) for p in pos))
        ys = sorted(set(round(p[1], 2) for p in pos))
        grid = dict(((round(p[0], 2), round(p[1], 2)), p[2]) for p in pos)

        def at(x, y):
            exact = grid.get((round(x, 2), round(y, 2)))
            if exact is not None:
                return exact

            def span(v, vs):
                if len(vs) == 1 or v <= vs[0]:
                    return vs[0], vs[0], 0.
                if v >= vs[-1]:
                    return vs[-1], vs[-1], 0.
                for i in range(len(vs) - 1):
                    if vs[i] <= v <= vs[i + 1]:
                        return vs[i], vs[i + 1], (v - vs[i]) / (vs[i + 1] - vs[i])
            x0, x1, tx = span(x, xs)
            y0, y1, ty = span(y, ys)
            g = lambda a, b: grid.get((a, b), rec.get("mean", 0.))
            return ((g(x0, y0) * (1 - tx) + g(x1, y0) * tx) * (1 - ty)
                    + (g(x0, y1) * (1 - tx) + g(x1, y1) * tx) * ty)
        return at

    def _results(self, rec, shape):
        """The positions a probing of the helper's points gives: recorded where the points were
        probed, else from the recorded bed (shape "bed") or level at the probe's offset ("flat")."""
        h = self.helper
        points = self._points()
        offsets = rec["offsets"]
        # where the firmware's results sit against the points asked for (the probe's offset)
        rp, rq = rec["points"], rec["positions"]
        dx = rq[0][0] - rp[0][0] if rp and rq else 0.
        dy = rq[0][1] - rp[0][1] if rp and rq else 0.
        at = self._surface(rec)
        out = []
        for p in points:
            x, y = p[0] + dx, p[1] + dy
            z = offsets[2] if shape == "flat" else at(x, y)
            out.append([x, y, z])
        return out, offsets

    def _probe_lines(self, rec, results):
        import re
        tpl = None
        for ln in rec.get("lines", []):
            m = re.match(r"^(.*?)(-?\d+\.(\d+)),(-?\d+\.\d+)(.*?z=)(-?\d+\.(\d+))(.*)$", ln, re.S)
            if m:
                tpl = m
                break
        if tpl is None:
            return []
        xd, zd = len(tpl.group(3)), len(tpl.group(7))
        return ["%s%.*f,%.*f%s%.*f%s" % (tpl.group(1), xd, r[0], xd, r[1], tpl.group(5), zd, r[2], tpl.group(8))
                for r in results]

    def _replay_mesh(self, gcmd, rec, shape):
        h = self.helper
        results, offsets = self._results(rec, shape or "bed")
        if shape is None:
            self._say(rec, self._probe_lines(rec, results), gcmd=gcmd)
        toolhead = self.printer.lookup_object("toolhead")
        hz = getattr(h, "horizontal_move_z", None)
        if results and hz is not None:
            toolhead.manual_move([None, None, hz], getattr(h, "lift_speed", 5.) or 5.)
            toolhead.manual_move([results[-1][0], results[-1][1]], getattr(h, "speed", 50.))
            toolhead.wait_moves()
        h.probe_offsets = tuple(offsets)
        if hasattr(h, "results"):
            h.results = results
        self.mesh_replayed += 1
        self.last = "bed mesh of %d points (%s)" % (len(results), shape or "recorded bed")
        logging.info("scribbler_instant: %s", self.last)
        return h.finalize_callback(tuple(offsets), results)

    def cmd_SCRIBBLER_MESH_DEFINE(self, gcmd):
        shape = gcmd.get("SHAPE", "flat").lower()
        if shape not in ("flat", "bed"):
            raise gcmd.error("SHAPE: flat or bed")
        name = gcmd.get("NAME", shape)
        rec = self._mesh_record()
        if rec is None:
            if shape == "bed":
                raise gcmd.error("No recorded bed for this printer's firmware: SHAPE=flat only")
            off = self.printer.lookup_object("probe").get_offsets()
            rec = {"offsets": list(off)[:3], "points": [], "positions": []}
        self.defined[name] = (rec, shape)
        gcmd.respond_info("scribbler: bed mesh '%s' defined (%s), SCRIBBLER_MESH_LOAD NAME=%s makes it the active one" % (name, shape, name))

    def cmd_SCRIBBLER_MESH_LOAD(self, gcmd):
        name = gcmd.get("NAME", "flat")
        if name not in self.defined:
            if name not in ("flat", "bed"):
                raise gcmd.error("No bed mesh '%s' defined (SCRIBBLER_MESH_DEFINE NAME=%s SHAPE=flat|bed)" % (name, name))
            self.cmd_SCRIBBLER_MESH_DEFINE(self.printer.lookup_object("gcode").create_gcode_command(
                "SCRIBBLER_MESH_DEFINE", "SCRIBBLER_MESH_DEFINE", {"SHAPE": name, "NAME": name}))
        bmc = self.printer.lookup_object("bed_mesh").bmc
        # the firmware's own BED_MESH_CALIBRATE (not a macro over it) at its configured points,
        # with these results in place of probing: the mesh is built, made active and kept as the
        # profile PROFILE (default "default") as that command does
        gcode = self.printer.lookup_object("gcode")
        self._force = self.defined[name]
        try:
            bmc.cmd_BED_MESH_CALIBRATE(gcode.create_gcode_command(
                "BED_MESH_CALIBRATE", "BED_MESH_CALIBRATE", {"PROFILE": gcmd.get("PROFILE", "default")}))
        finally:
            self._force = None
        rec, shape = self.defined[name]
        gcmd.respond_info("scribbler: bed mesh '%s' (%s) is the active one" % (name, shape))

    # ---- helpers

    def _numpy(self):
        import numpy
        return numpy

    def _write(self, rec):
        try:
            with open(RECORD_FILE, "a") as f:
                f.write(json.dumps(rec, sort_keys=True) + "\n")
            logging.info("scribbler_instant: recorded a %s into %s", rec["kind"], RECORD_FILE)
        except (IOError, OSError) as e:
            logging.info("scribbler_instant: could not record (%s)", e)

    def get_status(self, eventtime=None):
        return {"shaper": self.mode, "shaper_ready": self.fp is not None, "recorded_sweeps": len(self.sweeps),
                "bed_mesh": self.mesh_mode, "recorded_meshes": len(self.meshes), "mesh_replayed": self.mesh_replayed,
                "replayed": self.replayed, "real": self.real, "last": self.last}


def load_config(config):
    return ScribblerInstant(config)
