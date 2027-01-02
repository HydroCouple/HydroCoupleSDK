@page sdk_guide_python_components Components in Python

[TOC]

`hydrocouplesdk.component` has base classes for model components written in Python. You write what
the model does; the items, their metadata, the status and the connections are the SDK's own. A
compiled component reads the values of a Python one directly from memory, and the other way round.

```bash
pip install --pre hydrocouplesdk
```

## The first component

This is the linear reservoir of @ref sdk_guide_first_component, where the model is explained:

@snippet python_component/reservoir.py component

- `__init__` adds the arguments, which are there as soon as the component is.
- `on_initialize` is called once they have their values. It checks them, and adds the inputs and
  outputs, whose sizes may depend on them.
- `on_prepare` sets the initial state, and the outputs that it gives.
- `on_update` takes one step, and says with `True` or `False` whether that was the last. The values
  of connected inputs have been read by then.

Two more methods can be written. `on_validate` returns what keeps the component from running, as a
list of texts; its inputs are connected by then. `on_finish` closes what is open, also after a
failure.

A program drives it like any other component:

@snippet python_component/reservoir.py run

```text
   t (s)       S (m3)     Q (m3/s)      exact S
     600     774.4058     0.774406     774.4058
    1200     650.5971     0.650597     650.5971
    1800     582.6494     0.582649     582.6494
    2400     545.3590     0.545359     545.3590
    3000     524.8935     0.524894     524.8935
    3600     513.6619     0.513662     513.6619
    4200     507.4978     0.507498     507.4978
    4800     504.1149     0.504115     504.1149
    5400     502.2583     0.502258     502.2583
    6000     501.2394     0.501239     501.2394
    6600     500.6802     0.500680     500.6802
    7200     500.3733     0.500373     500.3733
```

These are the numbers of the C++ component, which has 278 lines.

## When something is wrong

An exception in an `on_...` method makes the component fail. It goes on to the caller, and its text
is a message of the component:

@snippet python_component/reservoir.py failure

```text
Failed: recession_constant must be positive (1/s), got -1.0
  error: Argument initialization failed: ValueError: recession_constant must be positive (1/s), got -1.0
```

`component.exception` keeps it.

## Arguments, inputs and outputs

What an argument holds follows from its default. What an input or output holds follows from the shape
it is given:

| | Argument | Input or output |
|---|---|---|
| One value, or a list | `add_argument("dt", 600.0)` | `add_output("flow", 3)` |
| A table | `add_argument("k", [[1, 2], [3, 4]])` | `add_output("depth", (20, 50))` |
| By identifier | `add_argument("area", {"S1": 2.5, "S2": 4.0})` | `add_output("flow", ["J1", "J2"])` |
| A time series | | `add_output("flow", 3, series=True)` |

- **Inputs and outputs.** `flow.values` is a NumPy array over the component's own memory: write to it,
  or assign to `flow.values`. `flow["J1"]` is the value of an identifier. An input without a provider
  keeps the values you give it. When a list is connected to one of another length, as many values are
  read as both have; an input by identifier refuses a provider with fewer.
- **Arguments.** `k.values` is a copy, and `k.value` the value of an argument that has one. Assign to
  either before the component is initialized; a document can do so too. A model that takes many short
  steps reads its arguments once, in `on_prepare`.
- **Time series.** `flow.append(time, values)` adds a time step, `flow.times` are the Julian days,
  `flow[-1]` is the last step and `flow.clear()` forgets all of them. An input that is a time series
  gets one more step before each `on_update`.
- **Kinds of values.** `float`, or `dtype=int` or `dtype=str`. Text is read as a tuple.
- **Dimensions.** `dimensions=("layer", "cell")` names the axes. The names appear in the files of a
  run.

What values mean is a `Quantity`. There are ready ones, such as `Quantity.flow_in_cms()`, and you can
make your own from a `Unit`, which takes its powers of the base dimensions
(@ref sdk_guide_quantities):

```python
Unit("ft3/s", 0.0283168, length=3, time=-1)
Quantity("Temperature", Unit("degC", offset=273.15, temperature=1), missing=-9999)
```

## In a composition

`instances` takes components to use as they are, by their id in the document. Here is the channel of
@ref sdk_guide_example in Python, with the compiled catchment and the document of
@ref sdk_guide_python.

@snippet python_component/chain.py channel

```text
last flow: [0.0618 0.0353 0.0972]
recorded: (24, 3)
```

The document's `routing_weight` replaces the default. An exception ends the run, and is the
`__cause__` of the `CompositionError`. A component that has finished is not used again: make a new one
for the next run.

## With a clock

A `TimeModelComponent` has a `start` and an `end`, which `on_initialize` sets, and its `on_update`
returns the time that it has reached. The component is done once that is the end:

@snippet python_component/chain.py clock

Times are Julian days; a `datetime` or a `numpy.datetime64` can be given as well. When every component
of a composition has a clock, the progress and the files have dates.

## Values changed on the way

An adapted output stands between an output and its consumers (@ref sdk_guide_adapted_outputs).
`adapt()` puts one of the SDK's own there, and an `AdaptedOutput` of yours computes what you like from
an array of the values:

@snippet python_component/chain.py adapted

```text
-0.316 m, -1.038 ft, highest 4.914 ft
```

Connect a consumer with `highest.add_consumer(gate.level)`. A workflow refreshes adapted outputs after
each step of the component they belong to. In a loop of your own, call `refresh()`.

## What a step costs

This is what a step takes longer than that of a compiled component, between two compiled components
with four values each, on an Apple M1 Max:

| `on_update` | Longer by |
|---|---|
| does nothing | 0.5 µs |
| multiplies the input's values and assigns them to the output | 2 µs |
| also reads the `value` of an argument | 6 µs |

With steps of a millisecond none of this matters. With shorter ones, keep the arrays and the
arguments' values in `on_prepare`, and compute in place: `np.multiply(inflow, k, out=outflow)` takes
half of the second row.

## What cannot be written in Python yet

- Inputs that take several providers (`IMultiInput`), and items on meshes, networks and rasters.
- A component library: a program in C++, such as HydroCouple Composer, does not find a component that
  is written in Python. A Python program passes it with `instances`.
- Checkpoints and derivatives.

A component may also implement `hydrocouple.core.IModelComponent` itself, without these base classes.
It then makes its own items, and a connected one keeps its `ModelInitializer` for as long as it is
used: the connections end with it. A complete one is in the SDK's tests,
`python/tests/python_component.py`.
