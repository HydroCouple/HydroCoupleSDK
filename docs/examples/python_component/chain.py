# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""The code of the guide's chapter on components in Python; python/tests runs it.

    python chain.py PLUGINS OUTPUT

PLUGINS holds the catchment of the tutorial as a component library, OUTPUT is
the folder to write to.
"""
import sys
from pathlib import Path

plugins, output = (Path(argument) for argument in sys.argv[1:])
document = Path(__file__).parents[1] / "python_composition" / "composition.json"

#! [channel]
import hydrocouplesdk
from hydrocouplesdk.component import ModelComponent


class Channel(ModelComponent):
    def __init__(self, id):
        super().__init__(id, caption="Channel")
        self.weight = self.add_argument("routing_weight", [0.5, 0.5, 0.5])

    def on_initialize(self):
        reaches = len(self.weight.values)
        self.inflow = self.add_input("lateral_inflow", reaches)
        self.flow = self.add_output("flow", reaches)

    def on_prepare(self):
        self.kept = self.weight.values
        self.steps = 0

    def on_update(self):
        self.flow.values = self.kept * self.flow.values + (1 - self.kept) * self.inflow.values
        self.steps += 1
        return self.steps == 24


channel = Channel("channel")
result = hydrocouplesdk.run(document, plugins, instances={"channel": channel},
                            output=output / "run")
print("last flow:", channel.flow.values.round(4))
print("recorded:", result.read("channel", "flow").shape)
#! [channel]

#! [clock]
from datetime import datetime

import numpy as np
from hydrocouplesdk.component import Quantity, TimeModelComponent


class Tide(TimeModelComponent):
    def on_initialize(self):
        self.level = self.add_output("level", 1, Quantity.length_in_meters())
        self.start, self.end = datetime(2026, 5, 1), datetime(2026, 5, 1, 12)

    def on_update(self):
        now = self.time + 1 / 24
        self.level.values = 1.5 * np.sin(2 * np.pi * (now - self.start) * 24 / 12.42)
        return now
#! [clock]

#! [adapted]
from hydrocouplesdk.component import AdaptedOutput, TimeSteppedWorkflow, adapt


class Highest(AdaptedOutput):
    """The highest values since the run began."""

    def on_initialize(self):
        self.highest = -np.inf

    def on_refresh(self, values):
        self.highest = np.maximum(self.highest, values)
        return self.highest


tide = Tide("tide")
workflow = TimeSteppedWorkflow()
workflow.add_model_component(tide)
workflow.initialize()
feet = adapt(tide.level, "linear_transform", multiplier=3.28084)
highest = Highest("highest", feet)
highest.initialize()
workflow.validate()
workflow.prepare()
while workflow.status.name != "Done":
    workflow.update()
workflow.finish()
print(f"{tide.level.values[0]:.3f} m, {feet.values[0]:.3f} ft, "
      f"highest {highest.values[0]:.3f} ft")
#! [adapted]
