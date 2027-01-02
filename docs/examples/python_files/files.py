# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""The code of the guide's chapter on files from Python; python/tests runs it.

    python files.py PLUGINS OUTPUT

PLUGINS holds the catchment and the channel of the tutorial as component
libraries, OUTPUT is the folder to write to.
"""
import sys
from pathlib import Path

plugins, output = (Path(argument) for argument in sys.argv[1:])
here = Path(__file__).parent
document = here.with_name("python_composition") / "composition.json"

#! [result]
import hydrocouplesdk

result = hydrocouplesdk.run(document, components=plugins, output=output / "run")
flow = result.read("channel", "flow")
print("recorded:", flow.shape)
#! [result]

#! [run]
from hydrocouplesdk.io import read_run

run = read_run(output / "run" / "run.json")
print(run.status, [component.id for component in run.components])
for recorded in run.results:
    print(recorded)
#! [run]

#! [part]
flow = run.result("channel", "flow")
print("last step:", flow[-1].round(4))
print("reach 0:", flow[::8, 0].round(4))
#! [part]

#! [mesh]
import numpy as np

from hydrocouplesdk.io import Mesh, NetCDFUGRIDWriter, read_ugrid_mesh

mesh = Mesh(node_x=[0, 10, 10, 0, 20], node_y=[0, 0, 10, 10, 5],
            node_z=[3.0, 2.5, 2.4, 2.9, 2.0],
            faces=[[0, 1, 2, 3], [1, 4, 2, -1]])

start = np.datetime64("2001-09-15T00:00")
with NetCDFUGRIDWriter(output / "depth.nc", mesh, horizontal_units="m", vertical_units="m") as file:
    file.add_field("depth", "face", units="m", standard_name="sea_floor_depth_below_sea_surface")
    for hour in range(3):
        file.write(start + np.timedelta64(hour, "h"), {"depth": np.array([0.5, 1.0]) + 0.1 * hour})

print(read_ugrid_mesh(output / "depth.nc"))
#! [mesh]

#! [raster]
from hydrocouplesdk.io import Raster

with Raster(here / "dem.asc") as raster:
    print(raster.shape, raster.bounds)
    print(raster.read(rows=slice(1, 3)).round(1))
#! [raster]

#! [record]
from hydrocouple.core import WorkflowStatus
from hydrocouplesdk.component import TimeSteppedWorkflow
from hydrocouplesdk.io import ModelInitializer, RunRecorder

composition = ModelInitializer(plugins)
composition.initialize(document)
workflow = TimeSteppedWorkflow()
for component in composition.components.values():
    workflow.add_model_component(component)
workflow.initialize()
problems = workflow.validate()
workflow.prepare()

writers = [{"type": "geopackage", "path": "results.gpkg"}]
with RunRecorder(workflow.model_components, writers, output=output / "own",
                 caption="My own loop") as recorder:
    while workflow.status != WorkflowStatus.Done:
        workflow.update()
        recorder.record()
    workflow.finish()
print(recorder.run)
#! [record]
