# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Runs the two released components from Python, and compares with their
published numbers, with the same run from C++, and with its speed.

    python check.py TERRAIN_REPOSITORY PROVIDER_REPOSITORY STAGE_LIBRARY

The repositories are those of TerrainRadiationComponent and
TimeSeriesProviderComponent, with a release build in dist/. STAGE_LIBRARY is
the test component that python/tests builds (stage). Everything is written to
output/ beside this file.
"""
import csv
import json
import statistics
import subprocess
import sys
import time
from pathlib import Path

import hydrocouplesdk
from hydrocouplesdk import CompositionRunner, run

HERE = Path(__file__).resolve().parent
OUTPUT = HERE / "output"
terrain, provider, stage = (Path(argument).resolve() for argument in sys.argv[1:])
CANYON = terrain / "docs" / "examples" / "canyon"
TERRAIN = next(terrain.glob("dist/*/*terrainradiation-component.so"))
PROVIDER = next(provider.glob("dist/*/*timeseriesprovider-component.so"))
failures = 0


def report(what, good, detail=""):
    global failures
    failures += not good
    print(f"{'ok  ' if good else 'FAIL'}  {what}{': ' + detail if detail else ''}")


def component(id, info, **arguments):
    return {"id": id, "info": {"component_info_id": info},
            "arguments": {name: {"values": value} for name, value in arguments.items()}}


def rows(path):
    """{(time, item): [values by index]} of a CSV result file."""
    found = {}
    with open(path, newline="") as file:
        for row in csv.DictReader(file):
            found.setdefault((float(row["time"]), row["item"]), []).append(float(row["value"]))
    return found


# ── The canyon example of the terrain component ──────────────────────────
TERRAIN_INFO = "terrainradiation.component"
settings = dict(terrain=[str(CANYON / "canyon.asc")], targets=[str(CANYON / "reaches.csv")],
                start_time=["2001-09-15 05:00"], end_time=["2001-09-15 19:00"],
                time_step=[3600], utc_offset=[-7])
WRITER = [{"type": "csv", "path": "results.csv"}]
result = run({"components": [component("canyon", TERRAIN_INFO, **settings)], "writers": WRITER},
             TERRAIN, output=OUTPUT / "canyon")
found = rows(OUTPUT / "canyon" / "results.csv")
lines = []
for when in sorted({when for when, _ in found}):
    sun, shade, light = (found[when, name] for name in
                         ("solar_elevation", "shade_factor", "shortwave_factor"))
    if sun[0] > 0:
        hour = round((when + 0.5) % 1 * 24)
        lines.append(f"{hour:4}   {sun[0]:12.1f}   {shade[0]:13.2f}   {light[0]:9.2f}"
                     f"   {shade[1]:14.2f}   {light[1]:9.2f}")
expected = (CANYON / "expected.txt").read_text().splitlines()[1:]
report("the canyon example gives its published numbers", lines == expected,
       f"{len(expected)} hours, {result.steps} steps")
if lines != expected:
    print("\n".join(lines))

# ── Weather from files, through the provider, into the terrain component ─
folder = OUTPUT / "weather"
folder.mkdir(parents=True, exist_ok=True)
REACHES = ["canyon", "plateau"]
for name, value in {"sunshine": lambda h, r: max(0, 900 - 25 * (h - 12) ** 2 - 10 * r),
                    "air": lambda h, r: 18 + h * 0.9 - r * 0.25,
                    "humidity": lambda h, r: 55 - h * 1.5 + r}.items():
    with open(folder / f"{name}.csv", "w") as file:
        print("time", *REACHES, sep=",", file=file)
        for hour in range(4, 21):
            print(f"2001-09-15 {hour:02}:00", *(value(hour, r) for r in range(2)), sep=",", file=file)
document = {
    "components": [
        component("weather", "timeseriesprovider.component",
                  source=[f"{name}.csv" for name in ("sunshine", "air", "humidity")],
                  columns=["elements"],
                  fields=[["sunshine", "sunshine", "W/m2", "", ""], ["air", "air", "degC", "", ""],
                          ["humidity", "humidity", "%", "", ""]],
                  start_time=["2001-09-15 05:00"], end_time=["2001-09-15 19:00"], time_step=[3600]),
        component("canyon", TERRAIN_INFO, **settings)],
    "connections": [{"from": {"component": "weather", "output": output},
                     "to": {"component": "canyon", "input": input}}
                    for output, input in {"sunshine": "shortwave_above", "air": "air_temperature",
                                          "humidity": "relative_humidity"}.items()],
    "writers": WRITER}
(folder / "composition.json").write_text(json.dumps(document, indent=2))

build = OUTPUT / "host"
subprocess.run(["cmake", "-S", HERE, "-B", build, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
                f"-DCMAKE_PREFIX_PATH={hydrocouplesdk.get_prefix()}"], check=True, stdout=subprocess.DEVNULL)
subprocess.run(["cmake", "--build", build], check=True, stdout=subprocess.DEVNULL)


def host(document, output, *libraries):
    text = subprocess.run([build / "host", document, output, *libraries], check=True,
                          capture_output=True, text=True).stdout
    steps, seconds = text.split()
    return int(steps), float(seconds)


result = run(folder / "composition.json", [PROVIDER, TERRAIN], output=folder / "python")
steps, _ = host(folder / "composition.json", folder / "cpp", PROVIDER, TERRAIN)
same = (folder / "python" / "results.csv").read_bytes() == (folder / "cpp" / "results.csv").read_bytes()
report("provider and terrain from Python and from C++ write the same file", same and steps == result.steps,
       f"{(folder / 'cpp' / 'results.csv').stat().st_size} bytes, {steps} steps")
found = rows(folder / "python" / "results.csv")
light = {round((when + 0.5) % 1 * 24): values for (when, item), values in found.items()
         if item == "shortwave_incident"}
report("the plateau gets the sunshine of the files at noon", abs(light[12][1] - 890) < 0.5,
       f"{light[12][1]:.1f} W/m2, and the canyon {light[12][0]:.1f}")

# ── Speed, on many short steps ───────────────────────────────────────────
STEPS = 200_000
chain = {"components": [component("up", "test.stage", offset=[2], steps=[STEPS]),
                        component("down", "test.stage", offset=[0.5], steps=[STEPS])],
         "connections": [{"from": {"component": "up", "output": "out"},
                          "to": {"component": "down", "input": "in"}}]}
folder = OUTPUT / "speed"
folder.mkdir(parents=True, exist_ok=True)
(folder / "composition.json").write_text(json.dumps(chain, indent=2))


def python(**options):
    with CompositionRunner(stage, output=folder / "python", **options) as runner:
        runner.open(folder / "composition.json")
        start = time.perf_counter()
        runner.run()
        return time.perf_counter() - start


def stepping():
    with CompositionRunner(stage, output=folder / "python") as runner:
        runner.open(folder / "composition.json")
        start = time.perf_counter()
        while runner.step():
            pass
        runner.finish()
        return time.perf_counter() - start


arms = {"C++": lambda: host(folder / "composition.json", folder / "cpp", stage)[1],
        "Python, run()": python,
        "Python, run() with progress": lambda: python(progress=lambda progress: None),
        "Python, step()": stepping}
times = {name: [] for name in arms}
for _ in range(9):
    for name, arm in arms.items():  # in turn, so that other load meets all alike
        times[name].append(arm())
print(f"\nmicroseconds per step, {STEPS} steps of two components, 9 runs: fastest, median")
for name, seconds in times.items():
    print(f"  {name:30} {min(seconds) / STEPS * 1e6:7.3f} {statistics.median(seconds) / STEPS * 1e6:7.3f}")
ratio = min(times["Python, run()"]) / min(times["C++"])
report("a run from Python is as fast as one from C++", ratio < 1.05, f"{ratio:.3f} of its time")
sys.exit(failures != 0)
