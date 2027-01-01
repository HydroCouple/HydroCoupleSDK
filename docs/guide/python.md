@page sdk_guide_python Compositions from Python

[TOC]

The Python package `hydrocouplesdk` runs composition documents (@ref sdk_guide_compositions) with
the SDK's own @ref HydroCouple::SDK::CompositionRunner. The time loop stays in C++, so a run started
from Python takes as long as the same run started from C++.

```bash
pip install --pre hydrocouplesdk
```

There are wheels for Linux, macOS and Windows, for Python 3.10 and newer. They bring `hydrocouple`, the
Python form of the interfaces, whose classes the components, inputs and outputs below are.

The examples use the catchment and the channel of @ref sdk_guide_example, built as component
libraries into a folder `plugins`. The document names the library of each component by the id of its
component info:

@include python_composition/composition.json

## Running a document

@snippet python_composition/run.py run

```text
completed after 24 steps
manifest: run.json
```

- `components` are component libraries, or folders with component libraries in them or one level
  down, which is where a downloaded component unpacks to. Nothing else is loaded: a library path in
  the document is not enough, because loading a library runs its code.
- `output` is the folder for the writers' files and the run manifest. Without it, they go where the
  document says, and there is a manifest only when the document asks for one.
- The document is the path of a JSON or YAML file, or a `dict`. The relative paths of a `dict` start
  from `directory`, or else from the current folder.

From a terminal:

```bash
python -m hydrocouplesdk run composition.json --components plugins --output out
```

What was recorded is read with `result.read("channel", "flow")`, every step of it: see
@ref sdk_guide_python_files. The result also holds the components, whose outputs can still be read:

@snippet python_composition/run.py values

```text
last flow: [0.0618 0.0353 0.0972]
```

## Step by step

@snippet python_composition/run.py steps

```text
stopped after 12 steps
```

Leaving the `with` block finishes the run: the files are complete, and the manifest of a run that
was left early says "stopped".

## Progress, and stopping

@snippet python_composition/run.py progress

```text
step 1 at None
step 2 at None
step 3 at None
stopped
```

`progress` gets the step, the Julian day reached and the share of the simulation period. The last
two are `None` here, because these components have no clock. It is called at most once every
`interval` seconds, 0.1 unless told otherwise, so that it does not slow short steps down.

While a run goes on, other Python threads go on too; one of them can call `runner.stop()`. Ctrl-C
ends the run after the step it is in and raises `KeyboardInterrupt`.

## When something is wrong

@snippet python_composition/run.py errors

```text
component 'catchment' needs example.catchment, which none of the given component libraries provides; they provide example.channel
```

A document that cannot be applied and a run that fails both raise `CompositionError`, with the
components' own messages. What was recorded until then is kept, and the manifest says "failed".

## Components written in Python

`instances` takes components to use as they are, by their id in the document:

```python
hydrocouplesdk.run("composition.json", components="plugins",
                   instances={"channel": MyChannel("channel")})
```

`MyChannel` implements `hydrocouple.core.IModelComponent`. Compiled components can feed it and be
fed by it, and its outputs are recorded with their dimensions and units. An exception that it raises
ends the run, and is the `__cause__` of the `CompositionError`. Its own code runs at Python's speed,
once per step. A complete one is in the SDK's tests, `python/tests/python_component.py`.

Inputs that take several providers (`IMultiInput`) cannot be written in Python yet.

## Your own time loop

@snippet python_composition/run.py workflow

```text
order: ['catchment', 'channel']
```

`ModelInitializer` applies a document without running it, and writes it back with `serialize()`. When
one of the components is written in Python, keep the `ModelInitializer` for as long as you use them:
the connections end with it.
`TimeSteppedWorkflow` and `PullDrivenWorkflow` are those of @ref sdk_guide_workflow. `RunRecorder`
records such a loop: see @ref sdk_guide_python_files.

## The compiler of a component

The loader takes a component library only if a compiler of the same major version as its own made it,
and names both when it refuses one. The released packages are made with Apple Clang 21 (Xcode 26.6) on
macOS and GCC 14 on Linux. On Windows a release build of any Visual Studio from 2019 on fits.

## One SDK per process

All components of a process share one SDK library: the one in this package, when `hydrocouplesdk` is
used before a component library is loaded by other means. A component built against another release of
the SDK then runs on this one. Components released for 2.0.0-beta.2 do; one built before that must be
built again.
