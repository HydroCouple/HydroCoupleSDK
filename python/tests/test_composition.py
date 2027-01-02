# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Runs compositions of compiled and Python components, and everything that
can go wrong with one."""

from __future__ import annotations

import gc
import json
import shutil
import signal
import subprocess
import sys
import threading
from pathlib import Path

import numpy as np
import pytest

import hydrocouplesdk
from hydrocouple.core import ArgumentInputType, ComponentStatus, WorkflowStatus
from hydrocouple.loader import load
from hydrocouplesdk import CompositionError, CompositionRunner, run
from hydrocouplesdk.component import PullDrivenWorkflow, TimeSteppedWorkflow
from hydrocouplesdk.io import ModelInitializer
from python_component import START, Multiplier

EXAMPLE = Path(__file__).resolve().parents[2] / "examples" / "serial_coupling"
LONG = 10 ** 7  # steps, some ten seconds: a run that is not stopped still ends


def stage(id, **arguments):
    return {"id": id, "info": {"component_info_id": "test.stage"},
            "arguments": {name: {"values": [value]} for name, value in arguments.items()}}


def link(source, target, output="out", input="in"):
    return {"from": {"component": source, "output": output},
            "to": {"component": target, "input": input}}


def chain(steps=3, **more):
    """up gives 2; down gives 0.5 more."""
    return {"components": [stage("up", offset=2, steps=steps),
                           stage("down", offset=0.5, steps=steps)],
            "connections": [link("up", "down")], **more}


def values(item):
    buffer = np.empty(item.shape)
    ok, message = item.get_values_into(buffer, [0], item.shape)
    assert ok, message
    return buffer.tolist()


def manifest(path):
    return json.loads(Path(path).read_text(encoding="utf-8"))


# ── A run ────────────────────────────────────────────────────────────────

def test_writes_what_the_cpp_program_writes(built, plugins, output):
    program = built / ("serial_coupling.exe" if sys.platform == "win32" else "serial_coupling")
    env = None
    if sys.platform == "win32":
        import os
        env = {**os.environ, "PATH": hydrocouplesdk.get_library_dir() + ";" + os.environ["PATH"]}
    subprocess.run([program, EXAMPLE / "composition.json", output / "cpp"], check=True, env=env)

    document = json.loads((EXAMPLE / "composition.json").read_text())
    for component in document["components"]:
        component["info"] = {"component_info_id": f"example.{component['id']}"}
    document["writers"] = [{"type": "csv", "path": "results.csv"}]
    result = run(document, plugins, output=output / "python")

    assert (result.status, result.steps) == ("completed", 24)
    assert (output / "python" / "results.csv").read_bytes() == (output / "cpp" / "results.csv").read_bytes()
    assert list(result.components) == ["catchment", "channel"]
    assert result.manifest == output / "python" / "run.json"
    record = manifest(result.manifest)
    assert record["run"]["status"] == "completed"
    assert [entry["item"] for entry in record["results"]] == ["runoff", "flow"]


@pytest.mark.parametrize("suffix", [".json", ".yaml"])
def test_runs_a_document_file(plugins, output, suffix):
    document = output / f"composition é{suffix}"
    text = json.dumps(chain(writers=[{"type": "csv", "path": "out/état.csv"},
                                     {"type": "geopackage", "path": "out/état.gpkg"}],
                            run={"manifest": "out/relevé.json"}))  # JSON is YAML too
    document.write_text(text, encoding="utf-8")
    result = run(document, [str(plugins)])
    assert result.manifest == output / "out" / "relevé.json"
    files = {entry["artifact"] for entry in manifest(result.manifest)["results"]}
    assert files == {"état.csv", "état.gpkg"}
    assert all((output / "out" / file).is_file() for file in files)
    assert values(result.components["down"].outputs[0]) == [2.5] * 4


def test_steps_one_at_a_time(plugins):
    with CompositionRunner(plugins) as runner:
        assert runner.workflow is None and runner.steps == 0
        runner.open(chain())
        assert runner.step() and runner.progress == (1, START + 1, pytest.approx(1 / 3))
        assert values(runner.components["down"].outputs[0]) == [2.5] * 4
        assert runner.workflow.status == WorkflowStatus.Updated
        assert runner.step() and not runner.step() and not runner.step()
        result = runner.finish()
    assert (result.status, result.steps, result.manifest) == ("completed", 3, None)
    assert runner.errors == []


def test_results_outlive_the_runner(plugins):
    down = run(chain(), plugins).components["down"]
    gc.collect()
    assert down.id == "down" and down.status == ComponentStatus.Finished
    assert values(down.outputs[0]) == [2.5] * 4
    assert down.inputs[0].provider is None  # the connection went with the runner


# ── Ending a run early ───────────────────────────────────────────────────

def test_progress_can_stop_the_run(plugins, output):
    seen = []

    def watch(progress):
        seen.append(progress)
        return progress.step < 4

    result = run(chain(LONG), plugins, output=output, progress=watch, interval=0)
    assert [progress.step for progress in seen] == [1, 2, 3, 4]
    assert seen[0].time == START + 1
    assert (result.status, result.steps) == ("stopped", 4)
    assert manifest(output / "run.json")["run"]["status"] == "stopped"


def test_an_exception_of_the_callback_ends_the_run(plugins, output):
    class Enough(Exception):
        pass

    def watch(progress):
        raise Enough

    with pytest.raises(Enough):
        run(chain(LONG), plugins, output=output, progress=watch)
    assert manifest(output / "run.json")["run"]["status"] == "stopped"


def test_leaving_the_block_early_is_recorded_as_stopped(plugins, output):
    with CompositionRunner(plugins, output=output) as runner:
        runner.open(chain())
        runner.step()
    assert runner.status == "stopped"
    assert manifest(output / "run.json")["run"]["status"] == "stopped"

    with pytest.raises(ZeroDivisionError):  # not hidden by the cleanup
        with CompositionRunner(plugins) as runner:
            runner.open(chain())
            1 / 0


def test_another_thread_runs_meanwhile_and_can_stop_it(plugins):
    runner = CompositionRunner(plugins)
    runner.open(chain(LONG))
    turns = []

    def other():
        for _ in range(20):
            turns.append(None)
            threading.Event().wait(0.005)
        runner.stop()

    thread = threading.Thread(target=other)
    thread.start()
    result = runner.run()
    thread.join()
    assert result.status == "stopped" and result.steps > 0
    assert len(turns) == 20


def test_ctrl_c_stops_the_run(plugins, output):
    # A process started in the background may have been told to ignore it.
    before = signal.signal(signal.SIGINT, signal.default_int_handler)
    timer = threading.Timer(0.2, signal.raise_signal, [signal.SIGINT])
    try:
        timer.start()
        with pytest.raises(KeyboardInterrupt):
            run(chain(LONG), plugins, output=output)
    finally:
        timer.join()
        signal.signal(signal.SIGINT, before)
    assert manifest(output / "run.json")["run"]["status"] == "stopped"


# ── What can go wrong ────────────────────────────────────────────────────

def test_a_failing_component_is_named(plugins, output):
    document = chain(writers=[{"type": "csv", "path": "results.csv"}])
    document["components"][1] = stage("down", fail_at=2)
    with pytest.raises(CompositionError) as caught:
        run(document, plugins, output=output)
    assert caught.value.errors[0] == "component 'down': the stage ran dry"
    assert str(caught.value).startswith("component 'down': the stage ran dry")
    assert caught.value.__cause__ is None
    assert manifest(output / "run.json")["run"]["status"] == "failed"

    document["components"][1] = stage("down", fail_at=-2)  # throws in C++
    with pytest.raises(CompositionError, match="the stage broke"):
        run(document, plugins, output=output)


def test_a_refused_argument_is_named(plugins):
    document = chain()
    document["components"][0] = stage("up", steps=0)
    with pytest.raises(CompositionError, match="(?s)up.*steps must be at least 1"):
        run(document, plugins)


def test_a_document_that_cannot_be_read(plugins, output):
    with pytest.raises(CompositionError, match="components.* must be an object with a string \"id\""):
        run({"components": [{"caption": "no id"}]}, plugins)
    (output / "broken.json").write_text("{")
    with pytest.raises(CompositionError, match="broken.json|JSON"):
        run(output / "broken.json", plugins)
    with pytest.raises(FileNotFoundError, match="nowhere.json"):
        run("nowhere.json", plugins)
    with pytest.raises(TypeError, match="directory"):
        run("nowhere.json", plugins, directory=".")


def test_an_instance_with_another_id(plugins):
    for host in (CompositionRunner(plugins, instances={"middle": Multiplier("other")}).open,
                 ModelInitializer(plugins, instances={"middle": Multiplier("other")}).initialize):
        with pytest.raises(CompositionError, match="'middle': it does not take the id"):
            host(python_between())


def test_missing_libraries(plugins, output):
    with pytest.raises(CompositionError, match="no component libraries were given"):
        run(chain())
    with pytest.raises(CompositionError, match="(?s)'up' needs test.stage.*provides; they provide "
                                               "example.catchment, example.channel"):
        run(chain(), [plugins / "catchment", plugins / "channel"])
    with pytest.raises(CompositionError, match="no component library or directory") as caught:
        run(chain(), output / "nowhere")
    assert isinstance(caught.value.__cause__, FileNotFoundError)


def test_a_library_that_cannot_be_loaded(plugins, output):
    library = next((plugins / "stage").iterdir())
    broken = output / f"broken{library.suffix}"
    broken.write_text("not a library")
    # Passed over in a directory when it is not needed, explained when it may be.
    assert run(chain(), [output, plugins]).status == "completed"
    with pytest.raises(CompositionError, match="(?s)'up' needs test.stage.*broken.* could not be loaded"):
        run(chain(), output)
    with pytest.raises(CompositionError, match="broken"):  # given by name, it must load
        run(chain(), [broken, plugins])


def test_two_libraries_with_one_component(plugins, output):
    library = next((plugins / "stage").iterdir())
    shutil.copy(library, output)
    with pytest.raises(CompositionError, match="test.stage is in more than one library"):
        run(chain(), [plugins, output])
    assert run(chain(), [library, plugins]).status == "completed"  # one library, named twice


# ── Components written in Python ─────────────────────────────────────────

def python_between():
    """up -> middle -> down, of which middle is written in Python."""
    return {"components": [stage("up", offset=2),
                           {"id": "middle"},
                           stage("down", offset=0.5)],
            "connections": [link("up", "middle", input="inflow"),
                            link("middle", "down", output="outflow")]}


def test_a_python_component_between_compiled_ones(plugins, output):
    middle = Multiplier("middle")
    document = python_between()
    middle.factor.values[0] = 10
    document["writers"] = [{"type": "csv", "path": "results.csv"}]
    result = run(document, plugins, instances={"middle": middle}, output=output)
    assert result.components["middle"] is middle
    assert values(result.components["down"].outputs[0]) == [20.5] * 4
    (record,) = (entry for entry in manifest(output / "run.json")["results"] if entry["item"] == "outflow")
    assert (record["component"], record["dimensions"], record["shape"]) == (
        "middle", ["time", "element"], [3, 4])


def test_a_python_component_that_raises_is_the_cause(plugins, output):
    middle = Multiplier("middle")
    middle.fails_on = "update"
    document = python_between()
    with pytest.raises(CompositionError, match="component 'middle': ArithmeticError: middle cannot update") as caught:
        run(document, plugins, instances={"middle": middle}, output=output)
    assert isinstance(caught.value.__cause__, ArithmeticError)
    assert manifest(output / "run.json")["run"]["status"] == "failed"


def test_a_component_loaded_beforehand(plugins):
    up, _, _ = load(next((plugins / "stage").iterdir()))
    result = run(chain(), plugins, instances={"up": up})
    assert result.components["up"] is up
    assert values(result.components["down"].outputs[0]) == [2.5] * 4


# ── Workflows and documents without a runner ─────────────────────────────

def test_relative_paths_start_from_the_current_folder_or_the_given_one(plugins, monkeypatch):
    monkeypatch.chdir(plugins)
    for directory, expected in (({}, plugins), ({"directory": plugins.parent}, plugins.parent)):
        initializer = ModelInitializer(plugins)
        initializer.initialize(chain(), **directory)
        for component in initializer.components.values():
            assert Path(component.reference_directory).resolve() == expected.resolve()


def test_time_stepped_workflow(plugins):
    initializer = ModelInitializer(plugins)
    initializer.initialize(chain())
    up, down = initializer.components.values()
    workflow = TimeSteppedWorkflow()
    for component in (down, up):
        workflow.add_model_component(component)
    workflow.initialize()
    assert workflow.validate() == []
    workflow.prepare()
    assert workflow.schedule == [[up], [down]]
    assert workflow.iterations_per_group == 1
    workflow.iterations_per_group = 5
    assert workflow.iterations_per_group == 5
    with pytest.raises(ValueError):
        workflow.iterations_per_group = 0
    steps = 0
    while workflow.status != WorkflowStatus.Done:
        workflow.update()
        steps += 1
    workflow.finish()
    assert steps == 3 and values(down.outputs[0]) == [2.5] * 4


def test_pull_driven_workflow(plugins):
    initializer = ModelInitializer(plugins)
    initializer.initialize(chain())
    up, down = initializer.components.values()
    workflow = PullDrivenWorkflow("pull")
    workflow.add_model_component(up)
    workflow.add_model_component(down)
    with pytest.raises(TypeError, match="expected an input"):
        workflow.trigger = down.outputs[0]
    workflow.trigger = down.inputs[0]
    assert workflow.trigger == down.inputs[0]
    workflow.initialize()
    assert workflow.validate() == []
    workflow.prepare()
    workflow.update()
    assert up.status == ComponentStatus.Updated and values(down.inputs[0]) == [2.0] * 4
    workflow.finish()


@pytest.mark.parametrize("keep", ["workflow", "down"])
def test_connections_last_as_long_as_the_components(plugins, keep):
    """A function that returns what it built does not return its initializer."""
    def build():
        initializer = ModelInitializer(plugins)
        initializer.initialize(chain())
        up, down = initializer.components.values()
        workflow = TimeSteppedWorkflow()
        workflow.add_model_component(up)
        workflow.add_model_component(down)
        return workflow if keep == "workflow" else down

    kept = build()
    gc.collect()
    down = kept.model_components[1] if keep == "workflow" else kept
    assert down.inputs[0].provider.model_component.id == "up"


@pytest.mark.parametrize("python", [False, True])
def test_a_composition_that_nobody_needs_is_freed(plugins, python):
    def alive():
        gc.collect()
        return sum(type(o) is ModelInitializer for o in gc.get_objects())

    before = alive()
    initializer = ModelInitializer(plugins, instances={"middle": Multiplier("middle")} if python else {})
    initializer.initialize(python_between() if python else chain())
    components = initializer.components
    del initializer
    assert alive() == before + (not python)
    assert (components["down"].inputs[0].provider is None) == python
    del components
    assert alive() == before


def test_components_move_to_a_new_composition(plugins):
    first = ModelInitializer(plugins)
    first.initialize({"components": [*chain()["components"], stage("last")],
                      "connections": [link("up", "down"), link("down", "last")]})
    up, down, last = first.components.values()
    second = ModelInitializer(plugins, instances={"up": up, "down": down})
    second.initialize(chain())
    assert last.inputs[0].provider is None
    del first, last
    gc.collect()  # the first composition leaves the connections of the second alone
    assert down.inputs[0].provider == up.outputs[0]
    assert up.outputs[0].consumers == [down.inputs[0]]


def test_a_document_is_written_back(plugins):
    initializer = ModelInitializer(plugins)
    initializer.initialize(chain())
    assert [component.id for component in initializer.components.values()] == ["up", "down"]
    assert initializer.document["connections"] == chain()["connections"]
    gain = initializer.components["down"].arguments[0]
    ok, message = gain.initialize('{"values": [3]}', ArgumentInputType.JSON)
    assert ok, message
    again = ModelInitializer(plugins)
    again.initialize(initializer.serialize())
    assert values(again.components["down"].arguments[0]) == [3.0]
    with pytest.raises(CompositionError, match="test.unknown"):
        document = chain()
        document["components"][0]["info"]["component_info_id"] = "test.unknown"
        ModelInitializer(plugins).initialize(document)


@pytest.mark.parametrize("script, page", [("python_composition/run.py", "python.md"),
                                          ("python_files/files.py", "python_files.md"),
                                          ("python_component/reservoir.py",
                                           "python_components.md"),
                                          ("python_component/chain.py",
                                           "python_components.md")])
def test_the_code_of_the_guide(plugins, output, script, page):
    docs = EXAMPLE.parents[1] / "docs"
    done = subprocess.run([sys.executable, docs / "examples" / script, plugins, output],
                          capture_output=True, text=True)
    assert done.returncode == 0, done.stderr
    page = (docs / "guide" / page).read_text(encoding="utf-8").splitlines()
    assert [line for line in done.stdout.splitlines() if line not in page] == []


# ── The command line ─────────────────────────────────────────────────────

def command(*arguments):
    return subprocess.run([sys.executable, "-m", "hydrocouplesdk", "run", *map(str, arguments)],
                          capture_output=True, text=True)


def test_command_line_runs_a_document(plugins, output):
    document = output / "composition.json"
    document.write_text(json.dumps(chain()))
    done = command(document, "--components", plugins, "--output", output / "out")
    assert done.returncode == 0, done.stderr
    assert done.stdout.splitlines()[0] == "completed after 3 steps"
    assert str(output / "out" / "run.json") in done.stdout

    failed = command(document)
    assert failed.returncode == 1
    assert "no component libraries were given" in failed.stderr
    assert "Traceback" not in failed.stderr
