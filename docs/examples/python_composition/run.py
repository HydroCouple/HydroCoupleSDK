# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""The code of the guide's chapter on Python; python/tests runs it.

    python run.py PLUGINS OUTPUT

PLUGINS holds the catchment and the channel of the tutorial as component
libraries, OUTPUT is the folder to write to.
"""
import sys
from pathlib import Path

plugins, output = (Path(argument) for argument in sys.argv[1:])
document = Path(__file__).with_name("composition.json")

#! [run]
import hydrocouplesdk

result = hydrocouplesdk.run(document, components=plugins, output=output / "run")
print(result.status, "after", result.steps, "steps")
print("manifest:", result.manifest.name)
#! [run]

#! [values]
import numpy as np

flow = result.components["channel"].outputs[0]
values = np.empty(flow.shape)
ok, message = flow.get_values_into(values, [0], flow.shape)
print("last flow:", values.round(4))
#! [values]

#! [steps]
from hydrocouplesdk import CompositionRunner

with CompositionRunner(plugins, output=output / "steps") as runner:
    runner.open(document)
    while runner.step():
        if runner.steps == 12:
            break
print(runner.status, "after", runner.steps, "steps")
#! [steps]

#! [progress]
def show(progress):
    print("step", progress.step, "at", progress.time)
    return progress.step < 3  # False stops the run


result = hydrocouplesdk.run(document, plugins, output=output / "short",
                            progress=show, interval=0)
print(result.status)
#! [progress]

#! [errors]
from hydrocouplesdk import CompositionError

try:
    hydrocouplesdk.run(document, components=plugins / "channel")
except CompositionError as error:
    print(error)
#! [errors]

#! [workflow]
from hydrocouplesdk.component import TimeSteppedWorkflow
from hydrocouplesdk.io import ModelInitializer

composition = ModelInitializer(plugins)
composition.initialize(document)

workflow = TimeSteppedWorkflow()
for component in composition.components.values():
    workflow.add_model_component(component)
workflow.initialize()
problems = workflow.validate()
workflow.prepare()
print("order:", [component.id for group in workflow.schedule for component in group])
workflow.update()
workflow.finish()
#! [workflow]
