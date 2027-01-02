# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""Components and adapted outputs written in Python. The expected numbers are
those of the C++ examples in ``docs/examples``."""

from __future__ import annotations

import gc
import math
import sys
import threading
import weakref
from datetime import datetime

import numpy as np
import pytest
from _hydrocouple._core import CppModelComponentWrapper
from _hydrocouple._temporal import as_time_model_component, as_time_series

from hydrocouple.core import (ArgumentInputType, ComponentStatus, DataKind, DimensionRole,
                              FundamentalUnitDimension, IModelComponent, LengthType,
                              ValueKind, WorkflowStatus)
from hydrocouplesdk import CompositionError, CompositionRunner, run
from hydrocouplesdk.component import (AdaptedOutput, ModelComponent, PullDrivenWorkflow, Quantity,
                                      TimeModelComponent, TimeSteppedWorkflow, Unit, adapt)
from hydrocouplesdk.io import ModelInitializer, to_julian_day
from test_composition import START, chain, link, stage, values

FLOW = Quantity.flow_in_cms()


class Scale(ModelComponent):
    """``out = factor * in``, for a number of steps."""

    def __init__(self, id="middle", size=4, steps=3):
        super().__init__(id, "Scale")
        self.factor = self.add_argument("factor", 1.0)
        self.size, self.steps, self.fails_on, self.calls = size, steps, None, []

    def _enter(self, method):
        self.calls.append(method)
        if method == self.fails_on:
            raise ArithmeticError(f"{self.id} cannot {method}")

    def on_initialize(self):
        self._enter("initialize")
        self.source = self.add_input("in", self.size, FLOW)
        self.product = self.add_output("out", self.size, FLOW)

    def on_validate(self):
        self._enter("validate")

    def on_prepare(self):
        self._enter("prepare")
        self.step = 0

    def on_update(self):
        self._enter("update")
        self.product.values = self.factor.value * self.source.values
        self.step += 1
        return self.step == self.steps

    def on_finish(self):
        self._enter("finish")


class ScaleByDay(TimeModelComponent):
    """The same with a clock: one step per day."""

    def __init__(self, id="middle", size=4, days=3):
        super().__init__(id)
        self.size, self.days = size, days

    def on_initialize(self):
        self.source = self.add_input("in", self.size, FLOW)
        self.product = self.add_output("out", self.size, FLOW)
        self.start, self.end = START, START + self.days

    def on_update(self):
        self.product.values = 10 * self.source.values
        return self.time + 1


def started(component):
    component.initialize()
    component.validate()
    component.prepare()
    return component


class Ports(ModelComponent):
    """Has the inputs and outputs that a test asks for."""

    def __init__(self, add, id="ports"):
        super().__init__(id)
        self.add = add

    def on_initialize(self):
        self.add(self)


def ports(add, id="ports"):
    component = Ports(add, id)
    component.initialize()
    return component


# ── Arguments, inputs and outputs ────────────────────────────────────────

def test_values_are_the_memory_of_the_component():
    component = ports(lambda c: c.add_output("out", 3, FLOW))
    out, = component.outputs
    view = out.values
    view[:] = [1, 2, 3]
    assert values(out) == [1, 2, 3]  # as C++ reads it
    assert out.set_values_from(np.array([9.0]), (1,), (1,)) == (True, "")
    assert view.tolist() == [1, 9, 3] and out.values is view
    out.values += 1
    out.values = out.values * 2
    assert view.tolist() == [4, 20, 8]
    out.values = 7
    assert view.tolist() == [7, 7, 7]
    with pytest.raises(ValueError):
        out.values = [1, 2]


@pytest.mark.parametrize("shape, dtype, given", [
    (2, float, [0.5, 1.5]), (2, int, [3, -4]), (2, str, ["J1", "é"]),
    ((2, 3), float, [[1, 2, 3], [4, 5, 6.5]]), ((2, 3), int, [[1, 2, 3], [4, 5, 6]]),
    ((1, 2), str, [["a", "b"]]), (["J1", "J2"], float, [0.5, 1.5]), (["J1", "J2"], int, [1, 2]),
    (["J1", "J2"], str, ["a", "b"]), (0, float, []), ((0, 3), float, np.empty((0, 3)))])
def test_every_kind_of_item(shape, dtype, given):
    component = ports(lambda c: (c.add_input("x", shape, FLOW, dtype=dtype),
                                 c.add_output("x", shape, FLOW, dtype=dtype)))
    source, target = component.outputs[0], component.inputs[0]
    kind = {float: DataKind.Float64, int: DataKind.Int32, str: DataKind.String}[dtype]
    for item in (source, target):
        assert item.data_kind == kind and item.shape == np.shape(given)
        assert item.model_component == component
        assert item.value_definition.unit.symbol == "m3 s-1"
    source.values = given
    source.add_consumer(target)
    assert target.provider is source and source.consumers == [target]
    component.on_update = lambda: True
    started(component)  # makes new items
    source, target = component.outputs[0], component.inputs[0]
    source.values = given
    source.add_consumer(target)
    component.update()
    expected = given if dtype is not str else (
        tuple(given) if np.ndim(given) == 1 else tuple(map(tuple, given)))
    assert np.array_equal(target.values, expected)
    assert isinstance(target.values, tuple) == (dtype is str)


def test_dimensions_have_names_and_roles():
    component = ports(lambda c: (c.add_output("a", 2), c.add_output("b", (2, 3)),
                                 c.add_output("c", ["J1"]), c.add_output("d", 2, series=True),
                                 c.add_output("e", (2, 3), dimensions=("layer", "cell"))))
    named = [[(d.id, d.role) for d in item.dimensions] for item in component.outputs]
    role = DimensionRole
    assert named == [[("element", role.Entity)], [("row", role.Row), ("column", role.Column)],
                     [("identifiers", role.Entity)],
                     [("time", role.Time), ("element", role.Entity)],
                     [("layer", role.Layer), ("cell", role.Unknown)]]
    series = ports(lambda c: c.add_output("f", 2, series=True, dimensions=("when", "gauge")))
    when, gauge = series.outputs[0].dimensions
    assert [when.role, gauge.role] == [role.Time, role.Unknown]
    assert [when.length_type, gauge.length_type] == [LengthType.Dynamic, LengthType.Static]
    width = ModelComponent("river").add_argument("width", {"R1": 2.0}, dimensions="stretch")
    assert [(d.id, d.role) for d in width.dimensions] == [("stretch", role.Entity)]


def test_quantities_and_units():  # as hydrocouple reads them
    powers = dict(length=3, mass=1, time=-1, current=2, temperature=-2, amount=4,
                  luminosity=5, angle=6)
    unit = Unit("x", 0.5, 273.15, caption="Strange", ucum="[x]", **powers)
    made = [Quantity("Strange things", unit, minimum=-1, maximum=9, missing=-999,
                     kind=ValueKind.Extensive, standard_name="strange", concept_uri="http://x"),
            Quantity("Share"), Quantity("Flow", Unit("ft3/s", 0.0283168, length=3, time=-1)),
            Quantity.length_in_feet(), Quantity.unitless("Count")]
    component = ports(lambda c: [c.add_output(str(i), 1, q) for i, q in enumerate(made)])
    strange, share, flow, feet, count = (item.value_definition for item in component.outputs)
    of = strange.unit
    assert [of.symbol, of.caption, of.ucum_code] == ["x", "Strange", "[x]"]
    assert [of.conversion_factor_to_si, of.offset_to_si] == [0.5, 273.15]
    of_dimension = {d.name: of.dimensions.power(d) for d in FundamentalUnitDimension}
    assert {name: power for name, power in of_dimension.items() if power} == {
        "Length": 3, "Mass": 1, "Time": -1, "ElectricCurrent": 2, "Temperature": -2,
        "AmountOfSubstance": 4, "LuminousIntensity": 5, "PlaneAngle": 6}
    assert [strange.caption, strange.min_value, strange.max_value, strange.missing_value] == [
        "Strange things", -1, 9, -999]
    assert [strange.value_kind, strange.standard_name, strange.concept_uri] == [
        ValueKind.Extensive, "strange", "http://x"]
    assert [q.caption for q in (share, flow, feet, count)] == [
        "Share", "Flow", "Length (ft)", "Count"]
    assert [feet.unit.conversion_factor_to_si, flow.unit.dimensions.power(
        FundamentalUnitDimension.Length)] == [pytest.approx(0.3048), 3]
    assert repr(unit) == "Unit('x')" and repr(made[1]) == "Quantity('Share')"


def test_arguments_take_what_a_host_gives():
    class Settings(ModelComponent):
        def __init__(self):
            super().__init__("settings")
            self.rate = self.add_argument("rate", 2, Quantity("Rate", Unit("1/s", time=-1)))
            self.count = self.add_argument("count", 5)
            self.name = self.add_argument("name", "north")
            self.weights = self.add_argument("weights", [1, 2.5])
            self.table = self.add_argument("table", [[1.0, 2.0]], dimensions=("x", "y"))
            self.invert = self.add_argument("invert", {"J1": 100.0, "J2": 99.2})
            self.exact = self.add_argument("exact", 3, FLOW, dtype=int)

    made = Settings()
    assert [a.id for a in made.arguments] == ["rate", "count", "name", "weights", "table", "invert",
                                              "exact"]
    assert [a.data_kind.name for a in made.arguments] == ["Float64", "Int32", "String", "Float64",
                                                          "Float64", "Float64", "Int32"]
    assert (made.rate.value, made.count.value, made.name.value) == (2.0, 5, "north")
    assert type(made.count.value) is int and type(made.rate.value) is float
    unit = made.rate.value_definition.unit
    assert (unit.symbol, unit.caption, unit.conversion_factor_to_si) == ("1/s", "1/s", 1.0)

    # as a document sets them
    for argument, text in [(made.rate, "[0.25]"), (made.weights, "[1, 2, 3, 4]"),
                           (made.name, '["south"]'), (made.table, "[[1, 2, 3], [4, 5, 6]]"),
                           (made.invert, '{"J3": 98.5, "J1": 100.0}')]:
        assert argument.initialize(text, ArgumentInputType.JSON) == (True, "")
    assert made.rate.value == 0.25 and made.weights.values.tolist() == [1, 2, 3, 4]
    assert made.name.value == "south" and made.table.values.shape == (2, 3)
    assert made.invert.identifiers == ("J1", "J3") and made.invert["J3"] == 98.5

    # and as Python does
    made.rate.value = 4
    made.weights.values = (5, 6, 7)
    made.table.values = np.ones((3, 1))
    made.invert.values = {"J9": 1.5}
    made.invert.values = [2.5]
    assert str(made.rate) == "[4.0]" and made.weights.values.tolist() == [5, 6, 7]
    assert made.table.shape == (3, 1) and str(made.invert) == '{"J9":2.5}'
    with pytest.raises(ValueError, match="read-only"):
        made.weights.values[0] = 1
    with pytest.raises(ValueError, match="has 3 values"):
        made.weights.value
    with pytest.raises(KeyError, match="J1"):
        made.invert["J1"]
    with pytest.raises(ValueError, match="'invert' has 1 identifiers, not 2"):
        made.invert.values = [1, 2]
    with pytest.raises(ValueError, match="'table' has 2 dimensions, not 1"):
        made.table.values = [1, 2]
    with pytest.raises(TypeError, match="'weights' has no identifiers"):
        made.weights.values = {"J1": 1}
    made.initialize()
    with pytest.raises(RuntimeError, match="__init__"):
        made.add_argument("late", 1.0)


@pytest.mark.parametrize("wrong, error, text", [
    (lambda c: c.add_argument("a", True), TypeError, "numbers or text"),
    (lambda c: c.add_argument("a", [1, None]), TypeError, "numbers or text"),
    (lambda c: c.add_argument("a", np.zeros((1, 1, 1))), ValueError, "one or two dimensions"),
    (lambda c: c.add_argument("a", 2 ** 31), OverflowError, "32 bits"),
    (lambda c: c.add_argument("a", 1.5, dtype=int), TypeError, "whole numbers"),
    (lambda c: c.add_argument("a", 1.5, dtype=bytes), TypeError, "float, int or str"),
    (lambda c: (c.add_argument("a", 1.0), c.add_argument("a", 1.0)), ValueError, "already"),
    (lambda c: c.add_argument("a", 1.0, dimensions=("x", "y")), ValueError, "1 dimensions, not 2"),
    (lambda c: c.add_input("a", 1), RuntimeError, "on_initialize"),
])
def test_refuses_wrong_arguments(wrong, error, text):
    with pytest.raises(error, match=text):
        wrong(ModelComponent("c"))


@pytest.mark.parametrize("wrong, error, text", [
    (lambda c: c.add_output("a", "J1"), TypeError, "as a list"),
    (lambda c: c.add_output("a", ["J1", "J1"]), ValueError, "twice"),
    (lambda c: c.add_output("a", -1), ValueError, "cannot have -1"),
    (lambda c: c.add_output("a", (1, 2, 3)), ValueError, "one or two dimensions"),
    (lambda c: c.add_output("a", 2.5), TypeError, "float"),
    (lambda c: c.add_output("a", ["J1"], series=True), ValueError, "per time step"),
    (lambda c: (c.add_output("a", 1), c.add_output("a", 1)), ValueError, "already"),
    (lambda c: c.add_output("a", 1)["J1"], TypeError, "neither identifiers"),
    (lambda c: c.add_output("a", 1).append(START, 1), TypeError, "not a time series"),
    (lambda c: setattr(c.add_output("a", 1, dtype=int), "values", 1.5), TypeError, "same_kind"),
    (lambda c: setattr(c.add_output("a", 1, dtype=str), "values", 1.5), TypeError, "text"),
])
def test_refuses_wrong_outputs(wrong, error, text):
    component = Ports(wrong)
    with pytest.raises(error, match=text):
        component.initialize()
    assert component.status == ComponentStatus.Failed and component.outputs == []


def test_by_identifier():  # docs/examples/ch07_id_based
    component = ports(lambda c: (c.add_output("node_inflow", ["J1", "J2", "J3"], FLOW),
                                 c.add_input("node_inflow", ["J1", "J2", "J3"], FLOW),
                                 c.add_input("wide", ["A", "B", "C", "D"], FLOW)))
    inflows, = component.outputs
    received, too_many = component.inputs
    inflows["J1"], inflows["J2"], inflows["J3"] = 0.5, 1.25, 2.0
    assert inflows.identifiers == ("J1", "J2", "J3") and inflows["J2"] == 1.25
    assert inflows.values.tolist() == [0.5, 1.25, 2.0]
    inflows.add_consumer(received)
    assert received.get_values_into(np.empty(3), (0,), (3,))[0]
    assert too_many.can_consume(inflows) == (False, "provider must be 1-D with at least 4 values")
    with pytest.raises(KeyError, match="J4"):
        inflows["J4"]
    names = ports(lambda c: c.add_output("name", ["J1", "J2"], dtype=str)).outputs[0]
    names["J2"] = "weir"
    assert names.values == ("", "weir")


def test_time_series():  # docs/examples/ch09_time_series_items
    t0, hour = to_julian_day(datetime(2026, 5, 1)), 1 / 24
    component = Ports(lambda c: (c.add_output("discharge", 2, FLOW, series=True),
                                 c.add_input("discharge", 2, FLOW, series=True)))
    component.on_update = lambda: False
    started(component)
    discharge, received = component.outputs[0], component.inputs[0]
    for step, row in enumerate([(1.0, 10.0), (2.0, 11.0), (3.0, 12.0)]):
        discharge.append(t0 + step * hour, row)
    assert discharge.shape == (3, 2) and discharge.values.tolist() == [[1, 10], [2, 11], [3, 12]]
    assert discharge[-1].tolist() == [3, 12] and discharge[0].tolist() == [1, 10]
    assert discharge.times.tolist() == [t0, t0 + hour, t0 + 2 * hour]
    assert as_time_series(discharge).time_span.duration == pytest.approx(2 * hour)
    discharge.add_consumer(received)
    component.update()  # takes the latest step
    discharge.append(datetime(2026, 5, 1, 3), [4.0, 13.0])
    component.update()
    assert received.values.tolist() == [[3, 12], [4, 13]]
    assert received.times == pytest.approx([t0 + 2 * hour, t0 + 3 * hour], abs=1e-9)
    with pytest.raises(IndexError, match="2 time steps"):
        received[2]
    received.clear()
    assert received.shape == (0, 2) and received.values.shape == (0, 2)
    with pytest.raises(TypeError, match="append"):
        discharge.values = 1


# ── The life of a component ──────────────────────────────────────────────

def test_it_is_a_component_like_any_other():
    component = Scale()
    assert isinstance(component, IModelComponent) and component.status == ComponentStatus.Created
    assert (component.id, component.caption) == ("middle", "Scale")
    seen = []
    kept = component.on_status_changed(
        lambda before, now, text, known, percent: seen.append((ComponentStatus(now).name, text)))
    component.factor.value = 3
    started(component)
    component.source.values = 2
    while component.status != ComponentStatus.Done:
        component.update()
    component.finish()
    assert values(component.outputs[0]) == [6] * 4 and component.errors() == []
    assert component.outputs == [component.product] and component.outputs[0] is component.product
    assert component.calls == ["initialize", "validate", "prepare"] + 3 * ["update"] + ["finish"]
    assert [name for name, _ in seen] == [
        "Initializing", "Initialized", "Validating", "Valid", "Preparing", "Updated", "Updating",
        "Updated", "Updating", "Updated", "Updating", "Done", "Finishing", "Finished"]
    assert seen[7] == ("Updated", "step 1 taken") and kept.connected


@pytest.mark.parametrize("method", ["initialize", "validate", "prepare", "update", "finish"])
def test_what_a_method_raises_reaches_the_caller(method):
    component = Scale()
    component.fails_on = method
    with pytest.raises(ArithmeticError, match=f"middle cannot {method}") as caught:
        started(component)
        component.update()
        component.finish()
    assert component.status == ComponentStatus.Failed
    assert component.exception is caught.value
    message, = [entry.message for entry in component.errors()]
    assert message.endswith(f"ArithmeticError: middle cannot {method}")
    if method != "finish":
        component.fails_on = None  # it can start again
        component.calls.clear()
        started(component)
        component.update()
        assert component.exception is None and component.status == ComponentStatus.Updated


def test_validate_says_what_is_missing():
    component = Scale()
    component.on_validate = lambda: [f"'{i.id}' needs a provider" for i in component.inputs
                                     if i.provider is None]
    component.initialize()
    assert component.validate() == ["'in' needs a provider"]
    assert component.status == ComponentStatus.Invalid
    component.on_validate = lambda: "one text will do"
    assert component.validate() == ["one text will do"]


def test_an_update_says_whether_it_was_the_last():
    component = started(Ports(lambda c: None))
    with pytest.raises(NotImplementedError, match="Ports has no on_update"):
        component.update()
    component.on_update = lambda: None
    with pytest.raises(TypeError, match="whether that was the last step, True or False, not None"):
        started(component).update()


def test_initialized_again_it_has_new_items():
    component = Scale()
    other = ports(lambda c: (c.add_input("in", 4), c.add_output("out", 4)), "other")
    component.initialize()
    first, view, source = component.product, component.product.values, component.source
    view[:] = 5
    first.add_consumer(other.inputs[0])
    other.outputs[0].add_consumer(source)
    component.initialize()
    assert other.outputs[0].consumers == [] and source.provider is None
    assert component.product is not first and component.outputs == [component.product]
    assert other.inputs[0].provider is None  # the connection went with the old one
    assert view.tolist() == [5] * 4 and values(first) == [5] * 4
    del first
    gc.collect()
    assert view.tolist() == [5] * 4
    texts = []
    kept = component.on_status_changed(lambda before, now, text, *progress: texts.append(text))
    for _ in range(2):
        component.fails_on = None
        started(component).update()
        component.fails_on = "update"
        with pytest.raises(ArithmeticError):
            component.update()
    assert texts.count("step 1 taken") == 2 and "step 2 taken" not in texts and kept.connected
    component.fails_on = "initialize"
    with pytest.raises(ArithmeticError):
        component.initialize()
    for items in ("inputs", "outputs"):  # as C++ has them
        assert getattr(CppModelComponentWrapper, items).__get__(component) == []


def test_the_clock():
    class Hourly(TimeModelComponent):
        def on_initialize(self):
            self.start = datetime(2026, 5, 1)
            self.end = np.datetime64("2026-05-01T02:30")
            self.steps = 0

        def on_update(self):
            self.steps += 1
            self.next_time = min(self.start + (self.steps + 1) / 24, self.end)
            return min(self.start + self.steps / 24, self.end)

    component = Hourly("clock")
    assert (component.start, component.end) == (None, None)
    component.initialize()
    timed, t0 = as_time_model_component(component), to_julian_day(datetime(2026, 5, 1))
    assert timed.simulation_period.duration == pytest.approx(2.5 / 24)
    assert component.time == component.next_time == t0
    component.validate()
    component.prepare()
    seen = []
    kept = component.on_status_changed(
        lambda before, now, text, known, percent:
        known and seen.append((ComponentStatus(now).name, text, round(percent))))
    while component.status != ComponentStatus.Done:
        component.update()
    assert seen == [("Updated", "reached 2026-05-01 01:00:00", 40),
                    ("Updated", "reached 2026-05-01 02:00:00", 80),
                    ("Done", "reached 2026-05-01 02:30:00", 100)]
    assert kept.connected
    assert timed.current_date_time.julian_day == component.end == timed.next_date_time_julian_day


def test_a_clock_starts_again():
    class Hours(TimeModelComponent):
        def __init__(self):
            super().__init__("hours")
            self.start, self.end = START, START + 0.5

        def on_update(self):
            if self.time > START:
                raise ArithmeticError("once is enough")
            return self.time + 1 / 24

    component = Hours()
    assert component.time == component.next_time == START
    for _ in range(2):
        started(component)
        assert component.time == component.next_time == START
        component.update()
        assert component.time == START + 1 / 24
        assert component.next_time == pytest.approx(START + 2 / 24, abs=1e-8)
        with pytest.raises(ArithmeticError):
            component.update()


def test_a_clock_must_be_set_and_move():
    component = TimeModelComponent("clock")
    component.initialize()
    component.validate()
    component.prepare()
    assert component.status == ComponentStatus.Failed
    assert "needs a start and a later end" in component.errors()[-1].message
    component = ScaleByDay()
    component.on_update = lambda: component.time
    started(component).update()
    assert component.status == ComponentStatus.Failed
    assert "which is not after day" in component.errors()[-1].message
    component.on_update = lambda: None
    with pytest.raises(TypeError, match="the day it has reached, not None"):
        started(component).update()


def test_many_small_steps_end_in_time():
    class Seconds(TimeModelComponent):
        def on_initialize(self):
            self.start, self.end, self.steps = START, START + 20000 / 86400, 0

        def on_update(self):
            self.steps += 1
            return self.start + self.steps / 86400

    class Hours(Seconds):
        def on_initialize(self):
            self.start, self.end, self.steps = START, START + 10, 0

        def on_update(self):
            self.steps += 1
            return self.time + 1 / 24  # adds up to a little less than 10 days

    for make, steps in ((Seconds, 20000), (Hours, 240)):
        component = started(make("steps"))
        while component.status != ComponentStatus.Done:
            component.update()
        assert component.steps == steps
    assert component.time < component.end


# ── Among compiled components ────────────────────────────────────────────

def between(**more):
    return {"components": [stage("up", offset=2, steps=3),
                           {"id": "middle", "info": {"component_info_id": "python"}},
                           stage("down", offset=0.5, steps=3)],
            "connections": [link("up", "middle"), link("middle", "down")], **more}


@pytest.mark.parametrize("make", [Scale, ScaleByDay])
def test_between_compiled_components(plugins, output, make):
    middle = make()
    document = between(writers=[{"type": "csv", "path": "out.csv"}])
    if make is Scale:
        document["components"][1]["arguments"] = {"factor": {"values": [10]}}
    seen = []
    result = run(document, plugins, instances={"middle": middle}, output=output,
                 progress=seen.append, interval=0)
    assert (result.status, result.steps) == ("completed", 3)
    assert values(result.components["down"].outputs[0]) == [20.5] * 4
    assert result.components["middle"] is middle and middle.status == ComponentStatus.Finished
    assert result.read("middle", "out")[-1].tolist() == [20] * 4
    assert seen[0].time == START + 1
    # the same component in another run, without the first
    del result
    if make is Scale:
        document["components"][1]["arguments"] = {"factor": {"values": [100]}}
    with pytest.raises(CompositionError, match="Created|initializ"):
        run(document, plugins, instances={"middle": middle})
    down = run(document, plugins, instances={"middle": make()}).components["down"]
    gc.collect()
    assert values(down.outputs[0]) == [200.5 if make is Scale else 20.5] * 4


@pytest.mark.parametrize("method", ["initialize", "validate", "prepare", "update", "finish"])
def test_what_it_raises_is_the_cause(plugins, method):
    middle = Scale()
    middle.fails_on = method
    with pytest.raises(CompositionError, match=f"middle cannot {method}") as caught:
        run(between(), plugins, instances={"middle": middle})
    assert isinstance(caught.value.__cause__, ArithmeticError)
    assert caught.value.__cause__ is middle.exception
    if method == "finish":  # it has failed, so it can begin again
        middle.fails_on = None
        middle.initialize()
        assert middle.exception is None


def test_ctrl_c_in_a_method_stays_what_it_is(plugins):
    middle = Scale()

    def interrupted():
        raise KeyboardInterrupt

    middle.on_update = interrupted
    with pytest.raises(KeyboardInterrupt):
        run(between(), plugins, instances={"middle": middle})


def test_connections_last_as_long_as_a_component(plugins):
    middle = Scale()
    ModelInitializer(plugins, instances={"middle": middle}).initialize(between())
    gc.collect()
    assert middle.inputs[0].provider.id == "out" and len(middle.outputs[0].consumers) == 1


def test_in_workflows_of_ones_own():
    up = ports(lambda c: c.add_output("out", 4, FLOW), "up")
    up.on_update = lambda: up.outputs[0].values.__iadd__(1)[0] == 3
    middle = Scale("middle")
    workflow = TimeSteppedWorkflow()
    for component in (middle, up):
        workflow.add_model_component(component)
    workflow.initialize()
    up.outputs[0].add_consumer(middle.source)
    workflow.validate()
    workflow.prepare()
    assert workflow.schedule == [[up], [middle]]
    seen = []
    while workflow.status != WorkflowStatus.Done:
        workflow.update()
        seen.append(middle.product.values[0])
    workflow.finish()
    assert seen == [1, 2, 3]

    pull = PullDrivenWorkflow("pull")
    up, middle = ports(lambda c: c.add_output("out", 4, FLOW), "up"), Scale("middle")
    up.on_update = lambda: up.outputs[0].values.__iadd__(1)[0] == 3
    last = ports(lambda c: c.add_input("in", 4, FLOW), "last")
    for component in (up, middle, last):
        pull.add_model_component(component)
    pull.initialize()
    up.outputs[0].add_consumer(middle.source)
    middle.product.add_consumer(last.inputs[0])
    pull.trigger = last.inputs[0]
    pull.validate()
    pull.prepare()
    pull.update()
    pull.update()
    assert last.inputs[0].values.tolist() == [2] * 4


# ── Adapted outputs ──────────────────────────────────────────────────────

def test_a_chain_of_the_sdks_adapted_outputs():  # docs/examples/ch08_adapter_chain
    t0, hour = to_julian_day(datetime(2026, 5, 1)), 1 / 24
    component = ports(lambda c: (c.add_output("flow", 1, FLOW, series=True),
                                 c.add_input("inflow", 1, Quantity.flow_in_cfs())))
    flow, inflow = component.outputs[0], component.inputs[0]
    for step, value in enumerate([10.0, 14.0, 12.0]):
        flow.append(t0 + step * hour, value)
    interpolated = adapt(flow, "temporal_interpolation", method="linear")
    interpolated.query_time = t0 + 1.5 * hour
    assert interpolated.values == pytest.approx([13], abs=1e-6)
    converted = adapt(interpolated, "linear_transform", multiplier=35.314666721)
    converted.add_consumer(inflow)
    component.on_update = lambda: False
    component.validate()
    component.prepare()
    component.update()
    assert inflow.values == pytest.approx([459.0907], abs=1e-4)
    flow.append(t0 + 3 * hour, 20.0)
    interpolated.refresh()
    interpolated.query_time = datetime(2026, 5, 1, 2, 30)
    converted.refresh()
    component.update()
    assert inflow.values == pytest.approx([565.0347], abs=1e-4)
    interpolated.query_time = t0 + 5 * hour
    converted.refresh()
    assert math.isnan(converted.values[0])
    assert inflow.provider is converted and converted.adaptee is interpolated
    with pytest.raises(ValueError, match="these do: temporal_interpolation"):
        adapt(flow, "relaxation")
    with pytest.raises(TypeError, match="no argument 'factor'; it has multiplier, offset"):
        adapt(interpolated, "linear_transform", factor=2)
    with pytest.raises(ValueError, match="^multiplier: "):
        adapt(interpolated, "linear_transform", multiplier="two")
    with pytest.raises(AttributeError, match="does not interpolate"):
        converted.query_time


class Relaxation(AdaptedOutput):
    def __init__(self, output, factor):
        super().__init__("relaxed", output, FLOW)
        self.factor = factor

    def on_initialize(self):
        self.before = None

    def on_refresh(self, values):
        if self.before is not None:
            values = (1 - self.factor) * self.before + self.factor * values
        self.before = values
        return values


def test_an_adapted_output_in_python_does_what_the_sdks_does():  # ch08_relaxation
    component = ports(lambda c: c.add_output("stage", 2))
    stage, = component.outputs
    stage.values = [1, 2]
    of_sdk, of_python = adapt(stage, "relaxation", relaxation_factor=0.5), Relaxation(stage, 0.5)
    of_python.initialize()
    assert of_sdk.values.tolist() == of_python.values.tolist() == [1, 2]
    told = []
    kept = of_python.on_value_changed(lambda *where: told.append(where))
    stage.values = [3, 6]
    for expected in ([2, 4], [2.5, 5], [2.75, 5.5]):
        for adapted in stage.adapted_outputs:
            adapted.refresh()
        assert of_sdk.values.tolist() == of_python.values.tolist() == expected
    assert len(told) == 3 and kept.connected
    doubled = adapt(of_python, "linear_transform", multiplier=2.0)  # follows it
    of_python.refresh()
    assert of_python.values.tolist() == [2.875, 5.75] and doubled.values.tolist() == [5.75, 11.5]
    assert of_python.value_definition.unit.symbol == "m3 s-1"
    of_python.initialize()  # a new run
    assert of_python.values.tolist() == [3, 6]


def test_an_adapted_output_may_give_fewer_values():
    class Total(AdaptedOutput):
        def on_refresh(self, values):
            return values.sum(axis=0)

    up = ports(lambda c: c.add_output("out", (3, 2), FLOW), "up")
    up.outputs[0].values = [[1, 2], [3, 4], [5, 6]]
    up.on_update = lambda: True
    middle = Scale("middle", size=2, steps=1)
    workflow = TimeSteppedWorkflow()
    for component in (up, middle):
        workflow.add_model_component(component)
    workflow.initialize()
    up.outputs[0].values = [[1, 2], [3, 4], [5, 6]]
    Total("total", up.outputs[0]).initialize()
    gc.collect()
    assert up.outputs[0].adapted_outputs == []  # nobody kept it
    total = Total("total", up.outputs[0])
    total.initialize()
    total.add_consumer(middle.source)
    del total
    gc.collect()  # its consumer keeps it
    workflow.validate()
    workflow.prepare()
    up.outputs[0].values *= 2
    workflow.update()
    assert middle.product.values.tolist() == [18, 24]


def test_what_an_adapted_output_raises():
    class Broken(AdaptedOutput):
        def on_refresh(self, values):
            raise ArithmeticError("no way")

    component = ports(lambda c: (c.add_output("out", 2), c.add_output("text", 2, dtype=str)))
    out, text = component.outputs
    broken = Broken("broken", out)
    for call in (broken.initialize, broken.refresh):
        with pytest.raises(ArithmeticError, match="no way"):
            call()
    with pytest.raises(RuntimeError, match="'broken': ArithmeticError: no way"):
        out.update_values()
    with pytest.raises(ValueError, match="already"):
        Broken("broken", out)
    with pytest.raises(TypeError, match="not float"):
        Broken("words", text)
    with pytest.raises(TypeError, match="expected an output"):
        Broken("nothing", component)
    with pytest.raises(RuntimeError, match="adapts one output"):
        broken.__init__("again", out)
    with pytest.raises(NotImplementedError, match="AdaptedOutput has no on_refresh"):
        AdaptedOutput("bare", out).initialize()


def test_half_made_objects_are_harmless():
    class Forgets(ModelComponent):
        def __init__(self):
            pass

    class ForgetsToo(AdaptedOutput):
        def __init__(self):
            pass

    component, adapted = Forgets(), ForgetsToo()
    component.initialize()
    assert component.id == "Forgets" and component.status == ComponentStatus.Initialized
    adapted.refresh()
    assert adapted.id == "ForgetsToo" and adapted.adaptee is None and adapted.values.shape == (0,)
    with pytest.raises(ValueError, match="nonempty"):
        ModelComponent("")


# ── Lifetimes ────────────────────────────────────────────────────────────

def test_the_garbage_collector_takes_it_back():
    component = started(Scale())
    component.kept = component.product.values  # which the collector cannot see through
    component.itself = component
    component.fails_on = "update"
    with pytest.raises(ArithmeticError):
        component.update()  # the traceback refers to it too
    gone = weakref.ref(component)
    view = component.product.values
    view[:] = 3
    del component
    gc.collect()
    assert gone() is None and view.tolist() == [3] * 4


def test_connected_components_go_together():
    first, second = started(Scale("first")), started(Scale("second"))
    first.product.add_consumer(second.source)
    adapted = Relaxation(first.product, 0.5)
    adapted.initialize()
    first.product.add_adapted_output(adapted)
    gone = [weakref.ref(thing) for thing in (first, second, adapted)]
    del first, adapted
    gc.collect()
    second.update()  # still has its provider
    assert gone[0]() is not None and second.source.provider.id == "out"
    del second
    gc.collect()
    assert [thing() for thing in gone] == [None] * 3


@pytest.mark.parametrize("order", ["component item view", "view item component",
                                   "item component view"])
def test_every_order_of_deletion(order):
    component = ports(lambda c: c.add_output("out", 1000))
    things = {"component": component, "item": component.outputs[0],
              "view": component.outputs[0].values}
    del component
    for name in order.split():
        del things[name]
        gc.collect()
        if "item" in things:
            things["item"].values = 1
            assert things["item"].model_component.id == "ports"
        if "view" in things:
            things["view"] += 1
            assert np.isfinite(things["view"]).all()


def test_memory_does_not_grow():
    def once():
        component = started(Scale(size=100_000))
        component.update()
        adapt(component.product, "linear_transform", multiplier=2.0)
        component.kept = component.product.values

    resource = pytest.importorskip("resource")
    scale = 1 if sys.platform == "darwin" else 1024
    for _ in range(20):
        once()
    gc.collect()
    before = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * scale
    for _ in range(200):  # each has 3 MB
        once()
        gc.collect()
    after = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss * scale
    assert after - before < 60e6


def test_threads_take_turns():
    components = [started(Scale(f"c{i}", size=10, steps=2000)) for i in range(4)]
    failures = []

    def drive(component, number):
        try:
            component.source.values = number
            while component.status != ComponentStatus.Done:
                component.update()
            component.finish()
            assert component.product.values.tolist() == [number] * 10
        except BaseException as error:
            failures.append(error)

    threads = [threading.Thread(target=drive, args=(c, i)) for i, c in enumerate(components)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    assert failures == [] and {c.status.name for c in components} == {"Finished"}


# ── The examples ─────────────────────────────────────────────────────────

def test_the_sine_wave_of_hydrocouple_in_a_tenth_of_the_lines():
    class SineWave(ModelComponent):
        def __init__(self, cells=10, steps=8):
            super().__init__("sine-wave", "Sine wave")
            self.cells, self.steps = cells, steps

        def on_initialize(self):
            self.field = self.add_output("sine-field", self.cells)

        def on_prepare(self):
            self.step = 0

        def on_update(self):
            phase = self.step / self.steps + np.arange(self.cells) / self.cells
            self.field.values = np.sin(2 * np.pi * phase)
            self.step += 1
            return self.step == self.steps

    component = started(SineWave(steps=4))
    for step in range(4):
        component.update()
        assert values(component.field) == pytest.approx(
            [math.sin(2 * math.pi * (step / 4 + i / 10)) for i in range(10)], abs=1e-15)
    component.finish()
    assert component.status.name == "Finished"
