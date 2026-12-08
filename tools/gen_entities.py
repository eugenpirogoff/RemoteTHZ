#!/usr/bin/env python3
"""Generate RemoteTHZ's model tables from OneESP32ToRuleThemAll.

For every supported heat-pump model:
  * properties: components/wp_core/property.h is run through the C
    preprocessor with the model's define (-DTHZ_504, ...), so the #if logic is
    exactly what upstream compiles. Emits (id, type, name) sorted by id.
  * entities: the model's YAML package tree (yaml/<model>.yaml -> base files)
    is walked, every `!include templates/wp_*.yaml` is resolved with the
    template defaults and core.yaml's interval substitutions. An entity whose
    property does not exist for the model aborts generation.

Usage: gen_entities.py <upstream repo> <out.h>
"""
import re
import subprocess
import sys
from pathlib import Path

import yaml


class Tagged:
    def __init__(self, tag, value):
        self.tag, self.value = tag, value


class Loader(yaml.SafeLoader):
    pass


def step_decimals(step):
    """Display decimals for a number entity: as many as its step has (0.01 -> 2)."""
    s = str(step).strip().strip('"')
    return len(s.split(".", 1)[1].rstrip("0")) if "." in s else 0


def _tagged(loader, suffix, node):
    if isinstance(node, yaml.MappingNode):
        value = loader.construct_mapping(node, deep=True)
    elif isinstance(node, yaml.SequenceNode):
        value = loader.construct_sequence(node, deep=True)
    else:
        value = loader.construct_scalar(node)
    return Tagged(suffix, value)


Loader.add_multi_constructor("!", _tagged)

NODES = ["Kessel", "HK1", "HK2", "Heizmodul", "FET", "MFG"]

# Bits of BETRIEBS_STATUS / BETRIEBS_STATUS_2 as decoded in yaml/thz_base.yaml.
STATUS_BITS = {
    "SCHALTPROGRAMM_AKTIV": ("BETRIEBS_STATUS", 0),
    "VERDICHTER": ("BETRIEBS_STATUS", 1),
    "HEIZEN": ("BETRIEBS_STATUS", 2),
    "KUEHLEN": ("BETRIEBS_STATUS", 3),
    "WARMWASSERBEREITUNG": ("BETRIEBS_STATUS", 4),
    "ELEKTRISCHE_NACHERWAERMUNG": ("BETRIEBS_STATUS", 5),
    "SERVICE": ("BETRIEBS_STATUS", 6),
    "EVU_SPERRE": ("BETRIEBS_STATUS", 7),
    "FILTERWECHSEL_BEIDE": ("BETRIEBS_STATUS", 8),
    "HEIZKREISPUMPE": ("BETRIEBS_STATUS", 10),
    "ABTAUEN_VERDAMPFER": ("BETRIEBS_STATUS", 11),
    "FILTERWECHSEL_ABLUFT": ("BETRIEBS_STATUS", 12),
    "FILTERWECHSEL_ZULUFT": ("BETRIEBS_STATUS", 13),
    "AUFHEIZPROGRAMM_AKTIV": ("BETRIEBS_STATUS", 14),
    "SOMMERBETRIEB_AKTIV": ("BETRIEBS_STATUS_2", 0),
    "OFEN_KAMIN_AKTIV": ("BETRIEBS_STATUS_2", 1),
    # Upstream: bit 9 is broken, LUEFTUNG is derived from ZULUFT_IST > 0.
    "LUEFTUNG": ("ZULUFT_IST", -1),
}

MAPPERS = {"getBetriebsart": "Betriebsart", "getPassivkuehlung": "Passivkuehlung", "getKuehlmodus": "Kuehlmodus"}


def load(path):
    with open(path, encoding="utf-8") as f:
        return yaml.load(f, Loader=Loader) or {}


def interval_seconds(value, subs):
    value = str(value).strip()
    if value.startswith("$"):
        value = str(subs[value[1:]])
    if value == "never":
        return 0
    m = re.fullmatch(r"(\d+)\s*(ms|s|min|h)", value)
    if not m:
        raise ValueError(f"unknown interval {value!r}")
    n, unit = int(m.group(1)), m.group(2)
    return {"ms": n // 1000, "s": n, "min": n * 60, "h": n * 3600}[unit]


def resolve_vars(template_path, given):
    defaults = (load(template_path).get("defaults") or {})
    merged = {**{k: str(v) for k, v in defaults.items()}, **{k: v if isinstance(v, list) else str(v) for k, v in given.items()}}
    return merged


def cstr(s):
    return '"' + str(s).replace("\\", "\\\\").replace('"', '\\"') + '"'


def walk(yaml_dir, rel, subs, out, climates, flags):
    doc = load(yaml_dir / rel)
    for k, v in (doc.get("substitutions") or {}).items():
        subs.setdefault(k, v)
    for f in (doc.get("esphome") or {}).get("build_flags") or []:
        flags.append(str(f))
    for c in doc.get("climate") or []:
        if isinstance(c, dict) and c.get("platform") == "wp_climate":
            climates[c["target_temp"]] = c
    for name, inc in (doc.get("packages") or {}).items():
        if not isinstance(inc, Tagged) or inc.tag != "include":
            continue
        spec = inc.value if isinstance(inc.value, dict) else {"file": inc.value}
        file = spec["file"]
        sub_rel = (Path(rel).parent / file)
        if Path(file).parts[0] != "templates":
            walk(yaml_dir, str(sub_rel), subs, out, climates, flags)
            continue
        template = Path(file).stem
        v = resolve_vars(yaml_dir / sub_rel, spec.get("vars") or {})
        key = v.get("sensor_name") or v.get("property") or v.get("name") or name
        # Later packages override earlier ones with the same id, like ESPHome
        # package merging (a model file can redefine a base entity).
        out[key] = (template, name, v)


# Models with the THZ-family value mappers (mapper.cpp/type.cpp branch the
# firmware is compiled with). WPL/TTF need their own mapper branch first.
MODELS = [
    ("thz5_5_eco.yaml", "THZ 5.5 eco"),
    ("thz504.yaml", "THZ 504"),
    ("thz404.yaml", "THZ 404"),
    ("thz304.yaml", "THZ 304"),
]


def type_names(repo):
    src = (repo / "components/wp_core/type.h").read_text()
    body = re.search(r"enum Type[^{]*\{(.*?)\};", src, re.S).group(1)
    return [m.group(1) for m in re.finditer(r"^\s*(et_\w+)", body, re.M)]


def model_properties(repo, define, types):
    src = (repo / "components/wp_core/property.h").read_text()
    # Drop includes and upstream's PROPERTY macro; substitute a marker macro.
    src = re.sub(r"^#\s*include.*$", "", src, flags=re.M)
    src = re.sub(r"#define PROPERTY\(NAME, VALUE, \.\.\.\)(?:.*\\\n)*.*\n", "", src)
    src = "#define PROPERTY(N, V, ...) @@P N V __VA_ARGS__ @@\n" + src
    out = subprocess.run(["clang", "-E", "-P", "-x", "c++", f"-D{define}", "-"], input=src,
                         capture_output=True, text=True, check=True).stdout
    props = {}
    for m in re.finditer(r"@@P (\w+) (0x[0-9a-fA-F]+)\s*([\w:]*)\s*@@", out):
        name, pid, typ = m.group(1), int(m.group(2), 16), (m.group(3).split("::")[-1] or "et_default")
        if typ not in types:
            raise ValueError(f"{name}: unknown type {typ}")
        props[name] = (pid, typ)
    return props


def build_entities(yaml_dir, model, subs, props):
    entries, climates, flags = {}, {}, []
    walk(yaml_dir, model, subs, entries, climates, flags)
    define = next(f[2:] for f in flags if re.fullmatch(r"-D(THZ|WPL|TTF|WPE)\w*", f))

    def pid(name):
        if name == "INDEX_NOT_FOUND":
            return "0x0000"
        if name not in props:
            raise ValueError(f"{model}: property {name} not defined for {define}")
        return f"0x{props[name][0]:04x}"

    rows, skipped = [], []
    for template, name, v in entries.values():
        node = v.get("target", "Kessel")
        if node not in NODES:
            raise ValueError(f"{name}: unknown target {node}")
        r = dict(id=name, kind=None, node=node, prop=None, prop2="INDEX_NOT_FOUND", scaler="1.0f",
                 unit="", decimals=0, interval=0, min="NAN", max="NAN", step="NAN",
                 writable="false", options="nullptr", mapper="None", bit=-1)
        if template in ("wp_generic", "wp_temperature"):
            r.update(kind="Sensor", prop=v["property"], unit=v.get("unit", "°C" if template == "wp_temperature" else ""),
                     decimals=int(v.get("accuracy_decimals", 1 if template == "wp_temperature" else 0)),
                     scaler=f'{float(v.get("scaler", "1.0"))}f', interval=interval_seconds(v.get("update_interval", "never"), subs))
            if v.get("writable") == "true":
                c = climates.get(v["property"])
                vis = (c or {}).get("visual") or {}
                step = ((vis.get("temperature_step") or {}).get("target_temperature")) or 0.5
                r.update(kind="Number", writable="true", min=f'{float(vis.get("min_temperature", 5))}f',
                         max=f'{float(vis.get("max_temperature", 65))}f', step=f"{float(step)}f")
        elif template == "wp_number":
            r.update(kind="Number", prop=v["property"], unit=v.get("unit", ""), writable="true",
                     decimals=int(v.get("accuracy_decimals", step_decimals(v.get("step", "1")))),
                     min=f'{float(v["min"])}f', max=f'{float(v["max"])}f', step=f'{float(v["step"])}f')
        elif template == "wp_select":
            opts = v["options"]
            if isinstance(opts, str):
                opts = yaml.safe_load(opts)
            # "Unbekannt" is what upstream shows for an unmapped value; the Mapper has no id
            # for it, so it can never be written. Keep it out of the writable options.
            opts = [o for o in opts if o != "Unbekannt"]
            r.update(kind="Select", prop=v["property"], writable="true", options=cstr("|".join(opts)),
                     mapper=MAPPERS[v["mapper_func_get"]])
        elif template == "wp_switch":
            r.update(kind="Switch", prop=v["property"], writable="true")
        elif template == "wp_text":
            r.update(kind="Text", prop=v["property"], interval=interval_seconds(v.get("update_interval", "never"), subs))
        elif template == "wp_ventilation":
            r.update(kind="Number", prop=v["property"], writable="true", min="0.0f", max="3.0f", step="1.0f")
        elif template == "wp_binary":
            src, bit = STATUS_BITS[v["name"]]
            r.update(kind="Bit", prop=src, bit=bit, interval=interval_seconds("$interval_medium", subs))
        elif template == "wp_generic_combined":
            # value = prop + prop2 * scaler (e.g. MWh + kWh * 0.001)
            r.update(id=v["sensor_name"], kind="Combined", prop=v["property"], prop2=v["scaled_property"],
                     scaler=f'{float(v.get("scaler", "0.001"))}f', unit=v.get("unit", ""),
                     decimals=int(v.get("accuracy_decimals", 3)), interval=interval_seconds(v.get("update_interval"), subs))
        elif template == "wp_daily_energy_combined":
            # value = kWh + Wh * 0.001, polled every 5 min upstream
            r.update(id=v["sensor_name"], kind="Combined", prop=v["property_kwh"], prop2=v["property_wh"],
                     scaler="0.001f", unit="kWh", decimals=int(v.get("accuracy_decimals", 2)), interval=300)
        else:
            skipped.append(f"{name} ({template})")
            continue
        r["prop"], r["prop2"] = pid(r["prop"]), pid(r["prop2"])
        rows.append(r)
    return define, rows, skipped


def main():
    repo, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    yaml_dir = repo / "yaml"
    subs = dict((load(yaml_dir / "core.yaml").get("substitutions") or {}))
    types = type_names(repo)
    rev = subprocess.run(["git", "-C", str(repo), "rev-parse", "--short", "HEAD"], capture_output=True, text=True).stdout.strip()

    lines = [f"// GENERATED by tools/gen_entities.py from OneESP32ToRuleThemAll @ {rev}. Do not edit.",
             "#pragma once", '#include "entity.h"', "", "namespace thz::gen {"]
    model_rows = []
    for model, label in MODELS:
        # The define comes from the model YAML; properties depend on it.
        define = next(f[2:] for f in (load(yaml_dir / model).get("esphome") or {}).get("build_flags", [])
                      if str(f).startswith("-D"))
        props = model_properties(repo, define, types)
        define2, rows, skipped = build_entities(yaml_dir, model, subs, props)
        assert define == define2
        ns = Path(model).stem
        lines.append(f"namespace {ns} {{  // {label} (-D{define})")
        if skipped:
            lines.append("// Not generated (handled in firmware or not applicable): " + ", ".join(skipped))
        lines.append("inline constexpr PropDef kProps[] = {")
        for name, (pid_, typ) in sorted(props.items(), key=lambda kv: kv[1][0]):
            lines.append(f"    {{0x{pid_:04x}, Type::{typ}, {cstr(name)}}},")
        lines.append("};")
        lines.append("inline constexpr EntityDef kEntities[] = {")
        for r in rows:
            lines.append(
                "    {{{id}, Kind::{kind}, Node::{node}, {prop}, {prop2}, {scaler}, {unit}, {decimals}, {interval}, "
                "{min}, {max}, {step}, {writable}, {options}, ValueMap::{mapper}, {bit}}},".format(
                    **{**r, "id": cstr(r["id"]), "unit": cstr(r["unit"])}))
        lines.append("};")
        lines.append(f"}}  // namespace {ns}")
        model_rows.append(f'    {{{cstr(label)}, {cstr(ns)}, {ns}::kProps, std::size({ns}::kProps), '
                          f'{ns}::kEntities, std::size({ns}::kEntities)}},')
        print(f"{label}: {len(props)} properties, {len(rows)} entities" + (f"; skipped {len(skipped)}" if skipped else ""))
    lines += ["inline constexpr ModelDef kModels[] = {", *model_rows, "};",
              f'inline constexpr const char* kUpstreamRev = "{rev}";', "}  // namespace thz::gen", ""]
    out_path.write_text("\n".join(lines), encoding="utf-8")


if __name__ == "__main__":
    main()
