#!/usr/bin/env python3
"""Adds what scribbler_instant.py recorded on an emulated printer to host/core/src/instant/recorded.json.

How a model is measured (see HANDOFF, "Instant input shaping"): on a test printer of that model,
put the extra in with `shaper: record` (and/or `bed_mesh: record`), restart Klipper, run the real
SHAPER_CALIBRATE (both axes) and BED_MESH_CALIBRATE, pull /tmp/scribbler_instant_record.jsonl, then

    python3 -I tools/instant-record.py MODEL RECORD.jsonl "what was measured, when, on what"

The file comes from the printer: it is read as data only. Spectra are kept up to 400 Hz (what
the firmwares' CSV writers and their analysis use lies below 200 Hz).
"""
import base64, json, os, struct, sys

KEEP_HZ = 400.0


def floats(text):
    raw = base64.b64decode(text)
    return list(struct.unpack("<%dd" % (len(raw) // 8), raw))


def pack(vals):
    return base64.b64encode(struct.pack("<%dd" % len(vals), *vals)).decode("ascii")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    model, path, about = sys.argv[1:]
    here = os.path.dirname(os.path.abspath(__file__))
    out_path = os.path.join(here, "..", "host", "core", "src", "instant", "recorded.json")
    with open(out_path) as f:
        out = json.load(f)
    entry = out["models"].setdefault(model, {"shaper": [], "bed_mesh": []})
    entry.setdefault("shaper", [])
    entry.setdefault("bed_mesh", [])
    keep = {}
    added = 0
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            r = json.loads(line)
            kind = r.get("kind")
            if kind == "sweep":
                for axis, d in r["data"].items():
                    bins = floats(d["freq_bins"])
                    n = sum(1 for b in bins if b <= KEEP_HZ)
                    keep[(r["id"], axis)] = n
                    for k in ("freq_bins", "psd_sum", "psd_x", "psd_y", "psd_z"):
                        d[k] = pack(floats(d[k])[:n])
                entry["shaper"] = [x for x in entry["shaper"] if not (x.get("kind") == "sweep" and x.get("id") == r["id"])]
                entry["shaper"].append(r)
                added += 1
            elif kind == "analysis":
                n = keep.get((r["sweep"], r["axis"]))
                if n is None:
                    sys.exit("an analysis before its sweep (%s %s)" % (r["sweep"], r["axis"]))
                for s in r["shapers"]:
                    s["vals"] = pack(floats(s["vals"])[:n])
                entry["shaper"] = [x for x in entry["shaper"] if not (x.get("kind") == "analysis" and x.get("sweep") == r["sweep"]
                                                                      and x.get("axis") == r["axis"] and x.get("key") == r["key"])]
                entry["shaper"].append(r)
                added += 1
            elif kind == "mesh":
                entry["bed_mesh"] = [x for x in entry["bed_mesh"] if x.get("fp") != r.get("fp")]
                entry["bed_mesh"].append(r)
                added += 1
    notes = entry.get("about", "")
    entry["about"] = (notes + " " if notes else "") + about
    with open(out_path, "w") as f:
        json.dump(out, f, indent=1, sort_keys=True)
        f.write("\n")
    print("%s: %d records added; %s" % (model, added, out_path))


main()
