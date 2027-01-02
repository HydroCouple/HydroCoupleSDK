# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
# distutils: language = c++
# cython: language_level = 3
"""Model components written in Python, over the SDK's own classes.

The items are the SDK's, so a component written in C++ reads their values
without coming through Python. Only the ``on_...`` methods run in Python.
"""

import json
import operator

import numpy as np

cimport cython
from cpython.ref cimport PyObject
from libc.stdint cimport int64_t
from libc.string cimport memcpy
from libcpp cimport bool as cbool
from libcpp.memory cimport make_shared, shared_ptr, unique_ptr
from libcpp.string cimport string
from libcpp.vector cimport vector

from _hydrocouple._core cimport (
    CppAdaptedOutputWrapper,
    CppArgumentWrapper,
    CppInputWrapper,
    CppModelComponentWrapper,
    CppOutputWrapper,
    DataKind,
    IAdaptedOutput,
    IArgument,
    IComponentDataItem,
    IIdentity,
    IInput,
    IModelComponent,
    IOutput,
    IUnit,
    IUnitDimensions_FundamentalUnitDimension as Fundamental,
    ValueKind,
    bind_argument,
    bind_identity,
    bind_input,
    bind_output,
    own_adapted_output,
    owned_by,
    wrap_token,
)

from hydrocouple.core import ArgumentInputType, ComponentStatus

from . import _core  # loads the SDK library first
from ._files import to_julian_day


cdef extern from "hydrocouplesdk/core/unit.h" namespace "HydroCouple::SDK" nogil:
    cdef cppclass _CppUnitDimensions "HydroCouple::SDK::UnitDimensions":
        void setPower(Fundamental dimension, double power)

    cdef cppclass _CppUnit "HydroCouple::SDK::Unit":
        _CppUnit(string caption, double factor, double offset) except +
        _CppUnitDimensions* dimensionsInternal()
        void setSymbol(string symbol)
        void setUcumCode(string code)
        @staticmethod
        _CppUnit* copy(const IUnit* source) except +

cdef extern from "hydrocouplesdk/core/valuedefinition.h" namespace "HydroCouple::SDK" nogil:
    cdef cppclass _CppQuantity "HydroCouple::SDK::Quantity":
        string caption()
        void setValueKind(ValueKind kind)
        void setStandardName(string name)
        void setConceptURI(string uri)
        void setMissingValue(double value)
        void setMinValue(double value)
        void setMaxValue(double value)
        @staticmethod
        _CppQuantity* flowInCMS() except +
        @staticmethod
        _CppQuantity* flowInCFS() except +
        @staticmethod
        _CppQuantity* lengthInMeters() except +
        @staticmethod
        _CppQuantity* lengthInFeet() except +
        @staticmethod
        _CppQuantity* areaInSquareMeters() except +
        @staticmethod
        _CppQuantity* volumeInCubicMeters() except +
        @staticmethod
        _CppQuantity* timeInDays() except +
        @staticmethod
        _CppQuantity* timeInSeconds() except +
        @staticmethod
        _CppQuantity* unitLess(string caption) except +

cdef extern from "hydrocoupletemporal.h" namespace "HydroCouple::Temporal" nogil:
    cdef cppclass IDateTime:
        double julianDay()

cdef extern from "component_bridge.h" namespace "HydroCouple::SDK::Python" nogil:
    cdef cppclass Meaning:
        Meaning(_CppQuantity* made)
        unique_ptr[_CppQuantity] quantity

    shared_ptr[Meaning] makeMeaning(const string& caption,
                                    const _CppUnit& unit) except +

    cdef enum class Role:
        Argument
        Input
        Output

    cdef enum class Layout:
        List
        Table
        ByIdentifier
        Series

    cdef cppclass Wanted:
        Role role
        Layout layout
        DataKind kind
        string id
        vector[int64_t] shape
        vector[string] identifiers
        vector[string] dimensions
        shared_ptr[Meaning] meaning

    cdef cppclass Item:
        const Layout layout
        IComponentDataItem* item()
        void* memory()
        void resize(const vector[int64_t]& shape,
                    const vector[string]& identifiers) except +
        void append(double julian_day, const void* values) except +
        void clear()
        void read(void* destination) except +
        void readStep(void* destination, int64_t step) except +
        void write(const void* source) except +

    cdef enum class Hook:
        Initialize
        Validate
        Prepare
        Update
        Finish

    cdef cppclass Reply:
        string problem
        vector[string] messages
        cbool last
        double time

    ctypedef cbool (*HookFunction)(void* self, Hook hook,
                                   Reply& reply) noexcept

    cdef cppclass _CppComponent "HydroCouple::SDK::Python::Component"(IModelComponent):
        _CppComponent(const string& id, void* self, HookFunction call) except +
        shared_ptr[Item] add(const Wanted& wanted) except +
        cbool setInstanceId(const string& id, string& message) except +

    cdef cppclass _CppClocked "HydroCouple::SDK::Python::ClockedComponent"(_CppComponent):
        _CppClocked(const string& id, void* self, HookFunction call) except +
        void setPeriod(double start, double end)
        IDateTime* currentDateTime()
        double nextDateTimeJulianDay()
        void setNext(double julian_day)

    _CppClocked* asClocked(_CppComponent* component)

    cdef cppclass Adapted:
        vector[int64_t] shape
        vector[double] values

    ctypedef cbool (*AdaptFunction)(void* self, Adapted* adapted,
                                    string& problem) noexcept

    cdef cppclass _CppAdapted "HydroCouple::SDK::Python::AdaptedOutput"(IAdaptedOutput):
        _CppAdapted(const string& id, IOutput* adaptee,
                    shared_ptr[Meaning] meaning, void* self,
                    AdaptFunction call) except +

    cdef cppclass Interpolation "HydroCouple::SDK::Temporal::TemporalInterpolationAdaptedOutput":
        void setQueryTime(double julian_day)
        double queryTime()

    vector[string] adaptersFor(IOutput* output) except +
    IAdaptedOutput* makeAdapter(const string& id, IOutput* output) except +
    Interpolation* asInterpolation(IAdaptedOutput* adapted)

    vector[string] identifiersOf(Item& made) except +
    vector[double] timesOf(Item& made) except +
    IArgument* asArgument(Item& made)
    IInput* asInput(Item& made)
    IOutput* asOutput(Item& made)


cdef string _utf8(str text) except *:
    return text.encode("utf-8")


# ---------------------------------------------------------------------------
# What values mean
# ---------------------------------------------------------------------------

@cython.final
cdef class Unit:
    """A unit of measure.

    ::

        Unit("1/s", time=-1)
        Unit("ft3/s", 0.0283168, length=3, time=-1)
        Unit("degC", offset=273.15, temperature=1)

    :param symbol: how it is written.
    :param factor: what a value is multiplied by, to have it in SI units.
    :param offset: what is then added.
    :param caption: its name, when that is not the symbol.
    :param ucum: its code in the Unified Code for Units of Measure.

    The other parameters are the powers of the base dimensions, 0 when they
    are left out.
    """

    cdef shared_ptr[_CppUnit] _unit
    cdef readonly str symbol  #: How it is written.

    def __init__(self, str symbol, double factor=1.0, double offset=0.0, *,
                 str caption=None, str ucum=None, double length=0,
                 double mass=0, double time=0, double current=0,
                 double temperature=0, double amount=0, double luminosity=0,
                 double angle=0):
        self.symbol = symbol
        self._unit.reset(new _CppUnit(_utf8(caption or symbol), factor, offset))
        self._unit.get().setSymbol(_utf8(symbol))
        if ucum is not None:
            self._unit.get().setUcumCode(_utf8(ucum))
        cdef _CppUnitDimensions* powers = self._unit.get().dimensionsInternal()
        powers.setPower(Fundamental.Length, length)
        powers.setPower(Fundamental.Mass, mass)
        powers.setPower(Fundamental.Time, time)
        powers.setPower(Fundamental.ElectricCurrent, current)
        powers.setPower(Fundamental.Temperature, temperature)
        powers.setPower(Fundamental.AmountOfSubstance, amount)
        powers.setPower(Fundamental.LuminousIntensity, luminosity)
        powers.setPower(Fundamental.PlaneAngle, angle)

    def __repr__(self):
        return f"Unit({self.symbol!r})"


cdef Quantity _quantity(_CppQuantity* made):
    cdef Quantity quantity = Quantity.__new__(Quantity)
    quantity._meaning = make_shared[Meaning](made)
    quantity.caption = made.caption().decode("utf-8")
    return quantity


@cython.final
cdef class Quantity:
    """What the values of an argument, input or output are.

    ::

        Quantity.flow_in_cms()
        Quantity("Recession constant", Unit("1/s", time=-1))

    :param caption: its name.
    :param unit: its :class:`Unit`; without one it is a plain number.
    :param minimum: the smallest value that makes sense.
    :param maximum: the largest value that makes sense.
    :param missing: the value that stands for none.
    :param kind: a ``hydrocouple.core.ValueKind``, which says how values are
        added up when they are mapped.
    :param standard_name: its name in the CF conventions.
    :param concept_uri: where it is defined.
    """

    cdef shared_ptr[Meaning] _meaning
    cdef readonly str caption  #: Its name.

    def __init__(self, str caption, Unit unit=None, *, minimum=None,
                 maximum=None, missing=None, kind=None, str standard_name=None,
                 str concept_uri=None):
        if unit is None:
            self._meaning = make_shared[Meaning](_CppQuantity.unitLess(_utf8(caption)))
        else:
            self._meaning = makeMeaning(_utf8(caption), unit._unit.get()[0])
        self.caption = caption
        cdef _CppQuantity* made = self._meaning.get().quantity.get()
        if minimum is not None:
            made.setMinValue(minimum)
        if maximum is not None:
            made.setMaxValue(maximum)
        if missing is not None:
            made.setMissingValue(missing)
        if kind is not None:
            made.setValueKind(<ValueKind><int>operator.index(kind))
        if standard_name is not None:
            made.setStandardName(_utf8(standard_name))
        if concept_uri is not None:
            made.setConceptURI(_utf8(concept_uri))

    def __repr__(self):
        return f"Quantity({self.caption!r})"

    @staticmethod
    def flow_in_cms():
        """A flow in cubic meters per second."""
        return _quantity(_CppQuantity.flowInCMS())

    @staticmethod
    def flow_in_cfs():
        """A flow in cubic feet per second."""
        return _quantity(_CppQuantity.flowInCFS())

    @staticmethod
    def length_in_meters():
        """A length in meters."""
        return _quantity(_CppQuantity.lengthInMeters())

    @staticmethod
    def length_in_feet():
        """A length in feet."""
        return _quantity(_CppQuantity.lengthInFeet())

    @staticmethod
    def area_in_square_meters():
        """An area in square meters."""
        return _quantity(_CppQuantity.areaInSquareMeters())

    @staticmethod
    def volume_in_cubic_meters():
        """A volume in cubic meters."""
        return _quantity(_CppQuantity.volumeInCubicMeters())

    @staticmethod
    def time_in_days():
        """A length of time in days."""
        return _quantity(_CppQuantity.timeInDays())

    @staticmethod
    def time_in_seconds():
        """A length of time in seconds."""
        return _quantity(_CppQuantity.timeInSeconds())

    @staticmethod
    def unitless(str caption="Unitless"):
        """A plain number."""
        return _quantity(_CppQuantity.unitLess(_utf8(caption)))


# ---------------------------------------------------------------------------
# Values between NumPy and the SDK
# ---------------------------------------------------------------------------

cdef void* _address(object array) except? NULL:
    return <void*><size_t>array.__array_interface__["data"][0]


cdef object _array(object values, DataKind kind, object shape=None):
    """``values`` as an array of the kind, in C order. Text stays as Python
    strings."""
    if kind == DataKind.String:
        array = np.asarray(values, object)
        for text in array.flat:
            if not isinstance(text, str):
                raise TypeError(f"expected text, got {text!r}")
    elif kind == DataKind.Int32:
        array = np.asarray(values)
        if array.size and array.dtype.kind not in "iu":
            raise TypeError(f"expected whole numbers, got {values!r}")
        if array.size and (array.min() < -2**31 or array.max() >= 2**31):
            raise OverflowError("whole numbers are limited to 32 bits")
        array = array.astype(np.intc)
    else:
        array = np.asarray(values, np.float64)
    if shape is not None:
        array = np.broadcast_to(array, shape)
    return np.ascontiguousarray(array).reshape(array.shape)


cdef DataKind _kind_of(object array) except *:
    if array.dtype.kind == "f":
        return DataKind.Float64
    if array.dtype.kind in "iu":
        return DataKind.Int32
    if array.dtype.kind == "U":
        return DataKind.String
    raise TypeError(f"values are numbers or text, not {array.dtype}")


cdef DataKind _kind_named(object dtype) except *:
    if dtype is float:
        return DataKind.Float64
    if dtype is int:
        return DataKind.Int32
    if dtype is str:
        return DataKind.String
    raise TypeError(f"dtype is float, int or str, not {dtype!r}")


cdef vector[string] _strings(object texts) except *:
    cdef vector[string] result
    for text in texts:
        if not isinstance(text, str):
            raise TypeError(f"expected text, got {text!r}")
        result.push_back(_utf8(text))
    return result


cdef tuple _decoded(const vector[string]& texts):
    return tuple([texts[i].decode("utf-8") for i in range(texts.size())])


cdef tuple _shape_of(Item* item):
    cdef vector[int64_t] shape = item.item().shape()
    return tuple([shape[i] for i in range(shape.size())])


cdef object _dtype_of(Item* item):
    return np.intc if item.item().dataKind() == DataKind.Int32 else np.float64


@cython.final
cdef class _Memory:
    """Holds one of the SDK's items for the arrays over its values.

    An array refers to this, not to the item's Python object: the garbage
    collector does not look into arrays, so one that a component keeps would
    otherwise keep the component for ever.
    """

    cdef shared_ptr[Item] item

    @property
    def __array_interface__(self):
        cdef Item* item = self.item.get()
        return {"version": 3, "shape": _shape_of(item),
                "typestr": np.dtype(_dtype_of(item)).str,
                "data": (<size_t>item.memory(), False)}


cdef object _copied(Item* item, object step=None):
    """All values, or those of one time step: a read-only array, or tuples of
    text. Both refuse to be written to, which would change nothing."""
    cdef vector[string] texts
    cdef void* destination
    cdef tuple shape = _shape_of(item)
    if step is not None:
        shape = shape[1:]
    cdef size_t size = 1
    for length in shape:
        size *= length
    array = None
    if item.item().dataKind() == DataKind.String:
        texts.resize(size)
        destination = texts.data()
    else:
        array = np.empty(shape, _dtype_of(item))
        destination = _address(array)
    if size and step is None:
        item.read(destination)
    elif size:
        item.readStep(destination, step)
    if array is not None:
        array.flags.writeable = False
        return array
    values = _decoded(texts)
    if len(shape) == 1:
        return values
    return tuple([values[row * shape[1]:(row + 1) * shape[1]]
                  for row in range(shape[0])])


cdef void _assign(Item* item, object array) except *:
    """Writes an array of :func:`_array` that has the item's shape."""
    cdef vector[string] texts
    if array.size == 0:
        return
    if item.item().dataKind() == DataKind.String:
        texts = _strings(array.flat)
        item.write(texts.data())
    else:
        item.write(_address(array))


# ---------------------------------------------------------------------------
# Arguments, inputs and outputs
# ---------------------------------------------------------------------------
# hydrocouple's wrapper classes with the item they wrap, so that it lives as
# long as they do. What an author uses is in the Python classes below.

@cython.final
cdef class _Held:
    cdef _Memory memory
    cdef object view  # the array over the values, once it was asked for
    cdef dict positions  # of the identifiers of an input or output


@cython.no_gc_clear
cdef class _ArgumentItem(CppArgumentWrapper):
    cdef _Held _held


@cython.no_gc_clear
cdef class _InputItem(CppInputWrapper):
    cdef _Held _held


@cython.no_gc_clear
cdef class _OutputItem(CppOutputWrapper):
    cdef _Held _held


cdef _Held _held_of(object item):
    if isinstance(item, _OutputItem):
        return (<_OutputItem>item)._held
    if isinstance(item, _InputItem):
        return (<_InputItem>item)._held
    return (<_ArgumentItem?>item)._held


cdef Item* _item_of(object item) except NULL:
    return _held_of(item).memory.item.get()


class Argument(_ArgumentItem):
    """A setting of a component; see :meth:`ModelComponent.add_argument`.

    A host may set it until the component is initialized, and may give it
    another number of values than its default has. So what is read here is a
    copy.
    """

    @property
    def values(self):
        """All values: a read-only array, or a tuple of text. Assigning
        changes the argument; one by identifier takes a ``dict`` too."""
        return _copied(_item_of(self))

    @values.setter
    def values(self, values):
        cdef Item* item = _item_of(self)
        cdef DataKind kind = item.item().dataKind()
        cdef vector[string] identifiers
        cdef vector[int64_t] shape
        cdef size_t axes = item.item().shape().size()
        if isinstance(values, dict):
            if item.layout != Layout.ByIdentifier:
                raise TypeError(f"'{self.id}' has no identifiers")
            identifiers = _strings(values)
            values = list(values.values())
        else:
            identifiers = identifiersOf(item[0])
        array = _array(values, kind)
        if array.ndim == 0:
            array = array.reshape((1,) * axes)
        if <size_t>array.ndim != axes:
            raise ValueError(f"'{self.id}' has {axes} dimensions, not {array.ndim}")
        if (item.layout == Layout.ByIdentifier
                and <size_t>array.size != identifiers.size()):
            raise ValueError(f"'{self.id}' has {identifiers.size()} identifiers, "
                             f"not {array.size}")
        for length in array.shape:
            shape.push_back(length)
        item.resize(shape, identifiers)
        _assign(item, array)

    @property
    def value(self):
        """The value of an argument that has one."""
        values = _copied(_item_of(self))
        if np.size(values) != 1:
            raise ValueError(f"'{self.id}' has {np.size(values)} values")
        return np.asarray(values, object).item()

    @value.setter
    def value(self, value):
        self.values = value

    @property
    def identifiers(self) -> tuple:
        """What the values belong to; empty when it is not by identifier."""
        return _decoded(identifiersOf(_item_of(self)[0]))

    def __getitem__(self, str identifier):
        """The value of an identifier."""
        try:
            position = self.identifiers.index(identifier)
        except ValueError:
            raise KeyError(identifier) from None
        return self.values[position]


class _Exchanged:
    """What inputs and outputs have in common."""

    @property
    def values(self):
        """The values: an array over the component's own memory, which writing
        to changes. Assigning copies into it.

        Text is a tuple, and a time series a read-only copy of all its time
        steps.
        """
        cdef _Held held = _held_of(self)
        if held.view is not None:
            return held.view
        cdef Item* item = held.memory.item.get()
        if (item.layout == Layout.Series
                or item.item().dataKind() == DataKind.String):
            return _copied(item)
        if 0 in _shape_of(item):
            held.view = np.empty(_shape_of(item), _dtype_of(item))
        else:
            held.view = np.asarray(held.memory)
        return held.view

    @values.setter
    def values(self, values):
        cdef Item* item = _item_of(self)
        if item.layout == Layout.Series:
            raise TypeError(f"'{self.id}' is a time series, which append() adds to")
        if item.item().dataKind() == DataKind.String:
            _assign(item, _array(values, DataKind.String, _shape_of(item)))
        else:
            np.copyto(self.values, values, casting="same_kind")

    @property
    def identifiers(self) -> tuple:
        """What the values belong to; empty when it is not by identifier."""
        return _decoded(identifiersOf(_item_of(self)[0]))

    @property
    def times(self):
        """The Julian days of a time series."""
        cdef Item* item = _item_of(self)
        if item.layout != Layout.Series:
            raise TypeError(f"'{self.id}' is not a time series")
        return np.array(timesOf(item[0]), np.float64)

    def clear(self):
        """Forget the time steps of a time series."""
        _item_of(self).clear()

    def __getitem__(self, key):
        """``item["J1"]`` is the value of an identifier, and ``item[-1]`` the
        last time step of a time series."""
        cdef Item* item = _item_of(self)
        if item.layout == Layout.ByIdentifier:
            return self.values[_position(self, key)]
        if item.layout != Layout.Series:
            raise TypeError(f"'{self.id}' has neither identifiers nor time "
                            f"steps; use its values")
        step, count = operator.index(key), _shape_of(item)[0]
        if not -count <= step < count:
            raise IndexError(f"'{self.id}' has {count} time steps")
        return _copied(item, step % count)

    def __setitem__(self, str identifier, value):
        position = _position(self, identifier)
        if _item_of(self).item().dataKind() == DataKind.String:
            values = list(self.values)
            values[position] = value
            self.values = values
        else:
            self.values[position:position + 1] = value


cdef object _position(object item, str identifier):
    cdef _Held held = _held_of(item)
    if held.positions is None:
        held.positions = {known: i for i, known in enumerate(item.identifiers)}
    return held.positions[identifier]


class Input(_Exchanged, _InputItem):
    """Values a component receives; see :meth:`ModelComponent.add_input`.

    Before each :meth:`ModelComponent.on_update` they are read from the output
    that is connected. Without one they stay as they are.
    """


class Output(_Exchanged, _OutputItem):
    """Values a component provides; see :meth:`ModelComponent.add_output`."""

    def append(self, time, values):
        """Add a time step to a time series.

        :param time: a Julian day, a ``datetime`` or a ``numpy.datetime64``.
        :param values: one value per element, or one for all.
        """
        cdef Item* item = _item_of(self)
        cdef DataKind kind = item.item().dataKind()
        cdef vector[string] texts
        if item.layout != Layout.Series:
            raise TypeError(f"'{self.id}' is not a time series")
        cdef double julian_day = to_julian_day(time)
        array = _array(values, kind, _shape_of(item)[1:])
        if kind == DataKind.String:
            texts = _strings(array.flat)
            item.append(julian_day, texts.data())
        else:
            item.append(julian_day, _address(array))


# ---------------------------------------------------------------------------
# Components
# ---------------------------------------------------------------------------

cdef tuple _DIMENSIONS = (("element",), ("row", "column"), ("identifiers",),
                          ("time", "element"))


@cython.no_gc_clear
cdef class _Component(CppModelComponentWrapper):
    """A component that owns its C++ side, which calls the ``on_...``
    methods."""

    cdef _CppComponent* _component
    cdef dict _arguments
    cdef dict _inputs
    cdef dict _outputs
    cdef bint _initializing
    cdef object _raised  # by the method just called, for a caller in Python
    cdef object _exception  # the first one since it was initialized
    cdef object _start
    cdef object _end

    cdef object _add(self, Role role, dict known, str id, int layout,
                     tuple shape, object identifiers, DataKind kind,
                     Quantity quantity, object dimensions):
        cdef Wanted wanted
        if id in known:
            raise ValueError(f"there is a '{id}' already")
        if len(set(identifiers)) != len(identifiers):
            raise ValueError(f"'{id}' has an identifier twice")
        wanted.role = role
        wanted.layout = <Layout>layout
        wanted.kind = kind
        wanted.id = _utf8(id)
        for length in shape:
            if not 0 <= operator.index(length) < 2**31:
                raise ValueError(f"'{id}' cannot have {length} values")
            wanted.shape.push_back(length)
        wanted.identifiers = _strings(identifiers)
        names = _DIMENSIONS[layout]
        if dimensions is not None:
            given = (dimensions,) if isinstance(dimensions, str) else tuple(dimensions)
            if len(given) != len(names):
                raise ValueError(f"'{id}' has {len(names)} dimensions, not "
                                 f"{len(given)}")
            names = given
        wanted.dimensions = _strings(names)
        if quantity is not None:
            wanted.meaning = quantity._meaning
        cdef _Held held = _Held()
        held.memory = _Memory()
        held.memory.item = self._component.add(wanted)
        cdef Item* made = held.memory.item.get()
        cdef _ArgumentItem argument
        cdef _InputItem input
        cdef _OutputItem output
        if role == Role.Argument:
            argument = _ArgumentItem.__new__(Argument, wrap_token())
            argument._held = held
            bind_argument(argument, asArgument(made[0]))
            item = argument
        elif role == Role.Input:
            input = _InputItem.__new__(Input, wrap_token())
            input._held = held
            bind_input(input, asInput(made[0]))
            item = input
        else:
            output = _OutputItem.__new__(Output, wrap_token())
            output._held = held
            bind_output(output, asOutput(made[0]))
            item = output
        known[id] = item
        return owned_by(item, self)

    cdef object _exchange(self, Role role, dict known, str id, object shape,
                          Quantity quantity, object dtype, bint series,
                          object dimensions):
        if not self._initializing:
            raise RuntimeError("inputs and outputs are added in on_initialize()")
        if isinstance(shape, str):
            raise TypeError("identifiers are given as a list")
        cdef int layout = <int>Layout.List
        identifiers = ()
        try:
            shape = (operator.index(shape),)
        except TypeError:
            shape = tuple(shape)
            if shape and all(isinstance(part, str) for part in shape):
                layout, identifiers, shape = <int>Layout.ByIdentifier, shape, ()
            elif len(shape) == 2:
                layout = <int>Layout.Table
            elif len(shape) != 1:
                raise ValueError(f"'{id}' can have one or two dimensions, not "
                                 f"{len(shape)}") from None
        if series:
            if layout != <int>Layout.List:
                raise ValueError("a time series has a number of values per "
                                 "time step")
            layout = <int>Layout.Series
        if layout == <int>Layout.ByIdentifier and dimensions is not None:
            raise ValueError("the dimension of values by identifier has a name")
        return self._add(role, known, id, layout, shape, identifiers,
                         _kind_named(dtype), quantity, dimensions)

    cdef void _answer(self, Hook hook, Reply& reply) except *:
        """Calls the author's method for ``hook``."""
        if hook == Hook.Initialize:
            self._exception = None
            self._inputs, self._outputs = {}, {}
            self._initializing = True
            try:
                self.on_initialize()
            except BaseException:
                self._inputs, self._outputs = {}, {}
                raise
            finally:
                self._initializing = False
        elif hook == Hook.Validate:
            problems = self.on_validate()
            if isinstance(problems, str):
                problems = [problems]
            reply.messages = _strings(problems or ())
        elif hook == Hook.Prepare:
            self.on_prepare()
        elif hook == Hook.Update:
            answer = self.on_update()
            if asClocked(self._component) == NULL:
                if not isinstance(answer, (bool, np.bool_)):
                    raise TypeError("on_update() returns whether that was the "
                                    f"last step, True or False, not {answer!r}")
                reply.last = bool(answer)
            elif answer is None:
                raise TypeError("on_update() returns the day it has reached, "
                                "not None")
            else:
                reply.time = to_julian_day(answer)
        else:
            self.on_finish()

    cdef object _reraise(self):
        if self._raised is not None:
            raise self._raised


cdef string _problem(object error):
    """``ValueError: the text``, as the last line of a traceback has it."""
    text = str(error)
    return (type(error).__name__
            + (": " + text if text else "")).encode("utf-8", "replace")


cdef cbool _call(void* self, Hook hook, Reply& reply) noexcept with gil:
    cdef _Component component = <_Component><object><PyObject*>self
    try:
        component._raised = None
        component._answer(hook, reply)
        return True
    except BaseException as error:
        component._raised = error
        if component._exception is None:
            component._exception = error
        reply.problem = _problem(error)
        return False


cdef object _new_component(object cls, bint clocked):
    cdef _Component component = _Component.__new__(cls, wrap_token())
    component._arguments, component._inputs, component._outputs = {}, {}, {}
    cdef string id = _utf8(cls.__name__)
    component._component = (
        <_CppComponent*>new _CppClocked(id, <void*>component, _call) if clocked
        else new _CppComponent(id, <void*>component, _call))
    component._ptr = <IModelComponent*>component._component
    component._owned.reset(component._ptr)
    bind_identity(component, <IIdentity*>component._ptr)
    return component


class ModelComponent(_Component):
    """Base class of a model component written in Python.

    Add the arguments in ``__init__`` and write the ``on_...`` methods the
    model needs, :meth:`on_update` at least::

        class Reservoir(ModelComponent):
            def __init__(self, id="reservoir"):
                super().__init__(id)
                self.k = self.add_argument("recession_constant", 1e-3)

            def on_initialize(self):
                self.inflow = self.add_input("inflow", 1, Quantity.flow_in_cms())
                self.outflow = self.add_output("outflow", 1, Quantity.flow_in_cms())

            def on_update(self):
                ...
                return False  # True after the last step

    It is a component like any other: connect it by hand, add it to a
    workflow, or give it to a composition with ``instances=``. Its status, its
    connected inputs and its adapted outputs are taken care of.

    When an ``on_...`` method raises, the component has failed, with the
    exception as its message. The exception goes on to a caller in Python, and
    is the cause of a composition's :class:`hydrocouplesdk.CompositionError`.

    :param id: its id; in a composition, the one the document has for it.
    :param caption: its name for people.
    """

    def __new__(cls, *args, **kwargs):
        return _new_component(cls, False)

    def __init__(self, str id, str caption=None):
        cdef string message
        if not (<_Component>self)._component.setInstanceId(_utf8(id), message):
            raise ValueError(message.decode("utf-8"))
        if caption is not None:
            self.caption = caption

    # ── What an author writes ────────────────────────────────────────────

    def on_initialize(self):
        """The arguments have their values: check them, and add the inputs and
        outputs. May be called again, after other arguments were set."""

    def on_validate(self):
        """Say what keeps the component from running, as a list of texts. The
        inputs are connected now."""

    def on_prepare(self):
        """Set the initial state and the outputs it gives."""

    def on_update(self):
        """Take one step. The values of connected inputs have been read.

        :returns: whether that was the last step.
        """
        raise NotImplementedError(f"{type(self).__name__} has no on_update()")

    def on_finish(self):
        """Close what is open. Also called after a failure."""

    # ── What it has for that ─────────────────────────────────────────────

    def add_argument(self, str id, default, Quantity quantity=None, *,
                     dtype=None, dimensions=None):
        """Add a setting, in ``__init__``.

        :param id: its id, by which a host and a document set it.
        :param default: a number, a text, a list or array of one or two
            dimensions of them, or a ``dict`` with a value per identifier.
        :param quantity: what the values are.
        :param dtype: ``float``, ``int`` or ``str``. By default that of
            ``default``, except that a quantity has ``float`` values.
        :param dimensions: a name per dimension.
        :returns: the :class:`Argument`.
        """
        cdef _Component component = self
        if self.status != ComponentStatus.Created:
            raise RuntimeError("arguments are added in __init__()")
        cdef int layout = <int>Layout.List
        identifiers = ()
        if isinstance(default, dict):
            layout, identifiers = <int>Layout.ByIdentifier, tuple(default)
            default = list(default.values())
        array = np.asarray(default)
        cdef DataKind kind = (
            _kind_named(dtype) if dtype is not None else _kind_of(array))
        if dtype is None and quantity is not None and kind == DataKind.Int32:
            kind = DataKind.Float64
        array = _array(array.tolist() if kind == DataKind.String else array, kind)
        if array.ndim == 0:
            array = array.reshape(1)
        elif array.ndim == 2:
            layout = <int>Layout.Table
        elif array.ndim > 2:
            raise ValueError(f"'{id}' can have one or two dimensions, not "
                             f"{array.ndim}")
        argument = component._add(Role.Argument, component._arguments, id,
                                  layout, array.shape, identifiers, kind,
                                  quantity, dimensions)
        _assign(_item_of(argument), array)
        return argument

    def add_input(self, str id, shape, Quantity quantity=None, *, dtype=float,
                  series=False, dimensions=None):
        """Add an input, in :meth:`on_initialize`.

        :param id: its id, by which it is connected.
        :param shape: the number of values, the numbers of rows and columns,
            or a list of identifiers that each have a value.
        :param quantity: what the values are.
        :param dtype: ``float``, ``int`` or ``str``.
        :param series: whether it is a time series, with ``shape`` values per
            time step. It gets a time step more before each
            :meth:`on_update`.
        :param dimensions: a name per dimension.
        :returns: the :class:`Input`.
        """
        cdef _Component component = self
        return component._exchange(Role.Input, component._inputs, id, shape,
                                   quantity, dtype, series, dimensions)

    def add_output(self, str id, shape, Quantity quantity=None, *, dtype=float,
                   series=False, dimensions=None):
        """Add an output, in :meth:`on_initialize`. The parameters are those
        of :meth:`add_input`.

        :returns: the :class:`Output`.
        """
        cdef _Component component = self
        return component._exchange(Role.Output, component._outputs, id, shape,
                                   quantity, dtype, series, dimensions)

    # ── As a host sees it ────────────────────────────────────────────────

    @property
    def arguments(self) -> list:
        """The arguments, in the order they were added."""
        return list((<_Component>self)._arguments.values())

    @property
    def inputs(self) -> list:
        """The inputs, in the order they were added."""
        return list((<_Component>self)._inputs.values())

    @property
    def outputs(self) -> list:
        """The outputs, in the order they were added."""
        return list((<_Component>self)._outputs.values())

    @property
    def exception(self):
        """What made the component fail, when an ``on_...`` method raised it;
        ``None`` again once it is initialized."""
        return (<_Component>self)._exception

    def initialize(self):
        """Read the arguments, and add the inputs and outputs."""
        super().initialize()
        (<_Component>self)._reraise()

    def validate(self) -> list:
        """What keeps the component from running; empty when nothing does."""
        problems = super().validate()
        (<_Component>self)._reraise()
        return problems

    def prepare(self):
        """Set the initial state."""
        super().prepare()
        (<_Component>self)._reraise()

    def update(self, required_outputs=None):
        """Read the inputs and take one step."""
        super().update(required_outputs)
        (<_Component>self)._reraise()

    def finish(self):
        """Close what is open."""
        super().finish()
        (<_Component>self)._reraise()


class TimeModelComponent(ModelComponent):
    """Base class of a model component with a clock.

    Set :attr:`start` and :attr:`end` in :meth:`on_initialize`.
    :meth:`on_update` takes a step from :attr:`time` and returns the day it
    has reached. The component is done once that is the end.
    """

    def __new__(cls, *args, **kwargs):
        return _new_component(cls, True)

    def on_update(self):
        """Take one step. The values of connected inputs have been read.

        :returns: the day it has reached: a Julian day, a ``datetime`` or a
            ``numpy.datetime64``. Small steps added up lose some microseconds
            each, so a long run had better count them:
            ``self.start + steps * seconds / 86400``.
        """
        raise NotImplementedError(f"{type(self).__name__} has no on_update()")

    @property
    def start(self):
        """The Julian day it starts at, or ``None`` until that is set. A
        ``datetime`` or ``numpy.datetime64`` can be assigned too."""
        return (<_Component>self)._start

    @start.setter
    def start(self, time):
        (<_Component>self)._start = to_julian_day(time)
        _set_period(self)

    @property
    def end(self):
        """The Julian day it ends at, set like :attr:`start`."""
        return (<_Component>self)._end

    @end.setter
    def end(self, time):
        (<_Component>self)._end = to_julian_day(time)
        _set_period(self)

    @property
    def time(self) -> float:
        """The Julian day it has reached."""
        return asClocked((<_Component>self)._component
                         ).currentDateTime().julianDay()

    @property
    def next_time(self) -> float:
        """The Julian day the next step is expected to reach: as long a step
        as the last, unless another day is assigned."""
        return asClocked((<_Component>self)._component).nextDateTimeJulianDay()

    @next_time.setter
    def next_time(self, time):
        asClocked((<_Component>self)._component).setNext(to_julian_day(time))


cdef void _set_period(_Component component) except *:
    if component._start is not None and component._end is not None:
        asClocked(component._component).setPeriod(component._start, component._end)


# ---------------------------------------------------------------------------
# Adapted outputs
# ---------------------------------------------------------------------------

@cython.no_gc_clear
cdef class _AdaptedItem(CppAdaptedOutputWrapper):
    cdef object _raised

    @property
    def values(self):
        """The values as of the last refresh, in a read-only array."""
        shape = self.shape
        array = np.empty(shape)
        if array.size:
            ok, message = self.get_values_into(array, (0,) * len(shape), shape)
            if not ok:
                raise RuntimeError(message)
        array.flags.writeable = False
        return array

    cdef object _reraise(self):
        raised, self._raised = self._raised, None
        if raised is not None:
            raise raised


cdef cbool _adapt(void* self, Adapted* adapted, string& problem) noexcept with gil:
    cdef _AdaptedItem item = <_AdaptedItem><object><PyObject*>self
    cdef size_t size
    try:
        item._raised = None
        if adapted == NULL:
            item.on_initialize()
            return True
        array = np.empty(adapted.values.size())
        size = adapted.values.size() * sizeof(double)
        if size:
            memcpy(_address(array), adapted.values.data(), size)
        shape = tuple([adapted.shape[i] for i in range(adapted.shape.size())])
        array = _array(item.on_refresh(array.reshape(shape)), DataKind.Float64)
        if array.ndim == 0:
            array = array.reshape(1)
        adapted.shape.clear()
        for length in array.shape:
            adapted.shape.push_back(length)
        adapted.values.resize(array.size)
        size = adapted.values.size() * sizeof(double)
        if size:
            memcpy(adapted.values.data(), _address(array), size)
        return True
    except BaseException as error:
        item._raised = error
        (&problem)[0] = _problem(error)
        return False


cdef CppOutputWrapper _to_adapt(object output, str id):
    if not isinstance(output, CppOutputWrapper):
        raise TypeError(f"expected an output of a component, got "
                        f"{type(output).__name__}")
    if id in [adapted.id for adapted in output.adapted_outputs]:
        raise ValueError(f"'{output.id}' has an adapted output '{id}' already")
    return <CppOutputWrapper>output


class AdaptedOutput(_AdaptedItem):
    """Base class of an adapted output written in Python, which stands between
    an output and its consumers and changes the values on the way::

        class Total(AdaptedOutput):
            def on_refresh(self, values):
                return values.sum()

        total = Total("total", catchments.outflow)
        total.initialize()
        total.add_consumer(channel.inflow)

    A workflow refreshes it after each step of the component it belongs to; in
    a loop of your own call ``refresh()``.

    :param id: its id, different from others on the same output.
    :param output: the output to adapt, or another adapted output.
    :param quantity: what the changed values are.
    """

    def __new__(cls, *args, **kwargs):
        cdef _AdaptedItem item = _AdaptedItem.__new__(cls, wrap_token())
        own_adapted_output(item, new _CppAdapted(
            _utf8(cls.__name__), NULL, shared_ptr[Meaning](), <void*>item, _adapt), None)
        return item

    def __init__(self, str id, output, Quantity quantity=None):
        cdef _AdaptedItem item = self
        cdef CppOutputWrapper adaptee = _to_adapt(output, id)
        cdef shared_ptr[Meaning] meaning
        if item._adaptee_wrapper is not None:
            raise RuntimeError("an adapted output adapts one output")
        if adaptee._ptr.dataKind() != DataKind.Float64:
            raise TypeError(f"the values of '{output.id}' are not float")
        if quantity is not None:
            meaning = quantity._meaning
        own_adapted_output(item, new _CppAdapted(
            _utf8(id), adaptee._output, meaning, <void*>item, _adapt), adaptee)

    def on_initialize(self):
        """A run begins: forget what was kept from the one before."""

    def on_refresh(self, values):
        """Change the values of the output.

        :param values: an array of your own with its current values.
        :returns: the values to give instead, as many as it takes.
        """
        raise NotImplementedError(f"{type(self).__name__} has no on_refresh()")

    def initialize(self):
        """Begin a run, with the values the output has now."""
        try:
            super().initialize()
        except RuntimeError:
            (<_AdaptedItem>self)._reraise()
            raise

    def refresh(self):
        """Compute the values from those the output has now."""
        try:
            super().refresh()
        except RuntimeError:
            (<_AdaptedItem>self)._reraise()
            raise


class SdkAdaptedOutput(_AdaptedItem):
    """One of the SDK's own adapted outputs, made by :func:`adapt`."""

    @property
    def query_time(self) -> float:
        """For ``temporal_interpolation``, the Julian day whose value it
        gives. A ``datetime`` or ``numpy.datetime64`` can be assigned too."""
        return _interpolation(self).queryTime()

    @query_time.setter
    def query_time(self, time):
        _interpolation(self).setQueryTime(to_julian_day(time))


cdef Interpolation* _interpolation(_AdaptedItem item) except NULL:
    cdef Interpolation* interpolation = asInterpolation(item._adapted)
    if interpolation == NULL:
        raise AttributeError(f"'{item.id}' does not interpolate in time")
    return interpolation


def adapt(output, str name, **arguments):
    """Put one of the SDK's own adapted outputs on an output.

    ::

        cubic_feet = adapt(reservoir.outflow, "linear_transform", multiplier=35.3147)
        cubic_feet.add_consumer(channel.inflow)

    :param output: an output with ``float`` values, or an adapted output.
    :param name: ``"linear_transform"`` (arguments ``multiplier`` and
        ``offset``), ``"relaxation"`` (``relaxation_factor``) or, on a time
        series, ``"temporal_interpolation"`` (``method``).
    :returns: the adapted output, initialized with the arguments. Connect its
        consumer with ``add_consumer()``.
    """
    cdef CppOutputWrapper adaptee = _to_adapt(output, "")
    cdef IAdaptedOutput* made = makeAdapter(_utf8(name), adaptee._output)
    if made == NULL:
        offered = ", ".join(_decoded(adaptersFor(adaptee._output))) or "none"
        raise ValueError(f"'{name}' does not fit '{output.id}'; these do: {offered}")
    cdef _AdaptedItem item = _AdaptedItem.__new__(SdkAdaptedOutput, wrap_token())
    own_adapted_output(item, made, adaptee)
    known = {argument.id: argument for argument in item.arguments}
    for id, value in arguments.items():
        if id not in known:
            raise TypeError(f"'{name}' has no argument '{id}'; it has "
                            f"{', '.join(sorted(known))}")
        ok, message = known[id].initialize(json.dumps(np.atleast_1d(value).tolist()),
                                           ArgumentInputType.JSON)
        if not ok:
            raise ValueError(f"{id}: {message}")
    item.initialize()
    return item
