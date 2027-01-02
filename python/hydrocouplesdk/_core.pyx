# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
# distutils: language = c++
# cython: language_level = 3
"""The SDK's composition classes, on top of ``hydrocouple``'s wrapper classes.

Importing this module loads the SDK library of this package. Component
libraries loaded afterwards share it, so it must be imported before them;
everything in ``hydrocouplesdk`` that loads a component sees to that.
"""

import json
import os
from collections import namedtuple
from dataclasses import dataclass, field
from functools import cached_property
from pathlib import Path

cimport cython
from cpython.exc cimport PyErr_CheckSignals
from libc.math cimport isfinite
from libcpp cimport bool as cbool
from libcpp.memory cimport unique_ptr
from libcpp.string cimport string
from libcpp.vector cimport vector

from _hydrocouple._core cimport (
    CppComponentDataItemWrapper,
    CppModelComponentWrapper,
    CppWorkflowComponentWrapper,
    IComponentDataItem,
    IIdentity,
    IInput,
    IModelComponent,
    IWorkflowComponent,
    bind_identity,
    model_component,
    owned_by,
    python_exception,
    wrap_model_component,
    wrap_token,
    wrap_workflow,
)

from ._libraries import ComponentLibraries


cdef extern from "<filesystem>" namespace "std::filesystem" nogil:
    cdef cppclass path:
        cbool empty() const

cdef extern from "hydrocouplesdk/io/runmanifest.h" namespace "HydroCouple::SDK::IO" nogil:
    cdef enum class RunStatus:
        Completed
        Failed
        Stopped
    string runStatusName(RunStatus status)

cdef extern from "hydrocouplesdk/io/modelinitializer.h" namespace "HydroCouple::SDK::IO" nogil:
    cdef cppclass _CppInitializer "HydroCouple::SDK::IO::ModelInitializer":
        IModelComponent* component(const string& id) except +

cdef extern from "composition_bridge.h" namespace "HydroCouple::SDK" nogil:
    cdef cppclass RunProgress:
        int step
        double time
        double fraction

    cdef cppclass _CppRunner "HydroCouple::SDK::CompositionRunner":
        void setOutputDirectory(path directory) except +
        void setDefaultManifest(path manifest) except +
        bint step() except +
        RunStatus run() except +
        RunStatus finish() except +
        void requestStop()
        RunStatus status()
        int stepCount()
        RunProgress progress() except +
        const vector[string]& errors()
        const path& manifestPath()
        const _CppInitializer& initializer()
        IWorkflowComponent* workflow()

    cdef cppclass _CppTimeStepped "HydroCouple::SDK::TimeSteppedWorkflow":
        _CppTimeStepped(string id) except +
        int iterationsPerGroup()
        void setIterationsPerGroup(int iterations)
        const vector[vector[IModelComponent*]]& schedule()

    cdef cppclass _CppPullDriven "HydroCouple::SDK::PullDrivenWorkflow":
        _CppPullDriven(string id) except +
        void setTrigger(IInput* trigger)

cdef extern from "composition_bridge.h" namespace "HydroCouple::SDK::Python" nogil:
    ctypedef IModelComponent* (*ResolveFunction)(
        void* self, const string& id, const string& info_id,
        cbool optional) noexcept
    ctypedef cbool (*ProgressFunction)(
        void* self, const RunProgress& progress) noexcept

    path pathOf(const string& utf8)
    string textOf(const path& location)
    vector[string] idsOf(const _CppInitializer& initializer)
    string specText(const _CppInitializer& initializer) except +

    cdef cppclass PythonRunner:
        PythonRunner(void* self, ResolveFunction resolve,
                     ProgressFunction progress, double interval) except +
        bint openText(const string& text, const string& directory,
                      string& message) except +
        bint openFile(const string& path, string& message) except +
        _CppRunner runner

    cdef cppclass PythonInitializer:
        PythonInitializer(void* self, ResolveFunction resolve) except +
        bint openText(const string& text, const string& directory,
                      string& message) except +
        bint openFile(const string& path, string& message) except +
        string serialize(const vector[string]& ids, string& message) except +
        void disconnect()
        _CppInitializer initializer

    _CppTimeStepped* asTimeStepped(IWorkflowComponent* workflow)
    _CppPullDriven* asPullDriven(IWorkflowComponent* workflow)
    IInput* asInput(IComponentDataItem* item)


class CompositionError(RuntimeError):
    """A composition could not be opened, or its run failed.

    :ivar errors: what went wrong, one text each, in the order it was found.
        Each names the component it is about.

    When a component written in Python raised, that exception is the cause
    (``__cause__``).
    """

    def __init__(self, errors):
        self.errors = [errors] if isinstance(errors, str) else list(errors)
        super().__init__("\n".join(self.errors))


Progress = namedtuple("Progress", ["step", "time", "fraction"])
Progress.__doc__ = """How far a run has come.

``time`` is the Julian day the component furthest behind has reached, and
``fraction`` the share of its simulation period it has covered, from 0 to 1;
each is ``None`` when no component reports it.
"""
Progress.step.__doc__ = "Workflow steps completed."


@dataclass(frozen=True)
class RunResult:
    """How a run ended."""

    status: str  #: ``"completed"``, or ``"stopped"`` when it ended early.
    steps: int  #: The number of steps taken.
    manifest: Path | None  #: The run manifest, when one was written.
    components: dict = field(repr=False)  #: The components, by id.

    @cached_property
    def recorded(self):
        """What the run recorded, as a :class:`hydrocouplesdk.io.Run`."""
        from ._files import read_run

        if self.manifest is None:
            raise ValueError("the run wrote no manifest; give it an output "
                             "folder")
        return read_run(self.manifest)

    def read(self, component, item, time=None):
        """Read the recorded values of a component's output; see
        :meth:`hydrocouplesdk.io.Run.read`."""
        return self.recorded.read(component, item, time)


cdef string _utf8(object text) except *:
    return os.fspath(text).encode("utf-8")


cdef list _texts(const vector[string]& texts):
    return [texts[i].decode("utf-8", "replace") for i in range(texts.size())]


# What a component keeps in place of its owner: that owner, and the initializer
# that connected it, whose end undoes the connections. The two keep each other
# alive. The garbage collector ends that, once nothing else needs them, by
# emptying the dict, as hydrocouple's own connections are freed.
@cython.no_gc_clear
cdef class _Composed:
    cdef object owner
    cdef dict initializer


# The C++ runner and initializer point at the component instances until they
# are destroyed, so the instances have to go last. They are held in a tuple,
# which the garbage collector cannot empty, by classes it does not clear
# either; __dealloc__ then destroys the C++ object before they are let go of.
@cython.no_gc_clear
cdef class _Host:
    """Finds the component instances of a document, and keeps them."""

    cdef object _libraries
    cdef dict _given
    cdef tuple _instances
    cdef object _raised

    def __cinit__(self, *args, **kwargs):
        self._instances = ()

    cdef void _take(self, object components, object instances) except *:
        self._libraries = ComponentLibraries(components)
        self._given = dict(instances or {})

    cdef IModelComponent* _instance(self, str id, str info_id) except NULL:
        component = self._given.get(id)
        if component is None:
            component = self._libraries.create(info_id, id)
            self._given[id] = component
        cdef CppModelComponentWrapper wrapper = model_component(component)
        if isinstance(wrapper._owner, _Composed):
            # It is initialized again, which may replace its inputs and
            # outputs: the composition it was in lets go of them first.
            for other in (<_Composed>wrapper._owner).initializer.values():
                (<_Host>other)._disconnect()
        self._instances += (wrapper,)
        return wrapper._ptr

    cdef void _disconnect(self) noexcept:
        pass

    cdef object _reraise(self):
        """Raises what a callback kept, if it kept something."""
        raised, self._raised = self._raised, None
        if raised is not None:
            raise raised

    cdef object _problem(self, object errors):
        """The exception for a composition that failed with ``errors``."""
        raised, self._raised = self._raised, None
        if raised is not None:
            errors = str(raised)
        else:
            for wrapper in self._instances:
                raised = python_exception(<CppModelComponentWrapper>wrapper)
                if raised is None:  # a hydrocouplesdk.component.ModelComponent
                    raised = getattr(wrapper, "exception", None)
                if raised is not None:
                    break
        if raised is not None and not isinstance(raised, Exception):
            return raised  # KeyboardInterrupt and the like stay what they are
        problem = CompositionError(errors)
        problem.__cause__ = raised
        return problem

    cdef dict _components(self, const _CppInitializer& initializer):
        """The components by id, in the document's order."""
        cdef vector[string] ids = idsOf(initializer)
        cdef dict components = {}
        for i in range(ids.size()):
            id = ids[i].decode("utf-8")
            component = self._given.get(id)
            if component is None:  # one that stands in for a recorded run
                component = wrap_model_component(initializer.component(ids[i]))
                if component is None:
                    continue
                owned_by(component, self)
            components[id] = component
        return components


cdef IModelComponent* _resolve(void* self, const string& id,
                               const string& info_id,
                               cbool optional) noexcept with gil:
    cdef _Host host = <_Host>self
    try:
        return host._instance(id.decode("utf-8"), info_id.decode("utf-8"))
    except BaseException as error:
        if not optional and host._raised is None:
            host._raised = error
        return NULL


@cython.no_gc_clear
cdef class CompositionRunner(_Host):
    """Runs a composition document, step by step or from start to end.

    :param components: files and directories with the component libraries the
        document needs. A directory is searched in itself and one level down.
        A document's own ``library`` entries are not loaded.
    :param instances: ``{id: component}`` for components to use as they are:
        written in Python (their ``id`` must be the document's), or loaded
        beforehand.
    :param output: the directory that relative paths of writers and of the run
        manifest start from, instead of the document's. With it, a run always
        writes a manifest: ``run.json`` when the document names none.
    :param progress: called with a :class:`Progress` during :meth:`run`;
        returning ``False`` stops the run, and an exception stops it and is
        raised.
    :param interval: the shortest time between two such calls, in seconds;
        0 calls it at every step.

    The steps are taken in C++ with the interpreter released, so other
    threads go on, and :meth:`stop` can be called from one. Ctrl-C stops a run
    after the step it is in::

        with CompositionRunner("plugins/") as runner:
            runner.open("composition.json")
            while runner.step():
                print(runner.progress)
    """

    cdef PythonRunner* _runner
    cdef object _progress
    cdef bint _reported

    def __cinit__(self, components=(), *, instances=None, output=None,
                  progress=None, double interval=0.1):
        self._take(components, instances)
        self._progress = progress
        self._runner = new PythonRunner(<void*>self, _resolve, _show, interval)
        if output is not None:
            self._runner.runner.setOutputDirectory(
                pathOf(_utf8(os.path.abspath(output))))
            self._runner.runner.setDefaultManifest(pathOf(_utf8("run.json")))

    def __dealloc__(self):
        del self._runner

    def __enter__(self):
        return self

    def __exit__(self, kind, value, trace):
        self._reported = self._reported or kind is not None
        self.finish()

    def open(self, document, directory=None):
        """Apply a document: create, configure and connect its components,
        prepare them and open the writers. A runner opens one document.

        :param document: the path of a ``.json``, ``.yaml`` or ``.yml``
            document, or the document itself as a ``dict``.
        :param directory: where the relative paths of a ``dict`` start from;
            the current directory by default.
        :raises CompositionError: with the components' own messages.
        """
        cdef string message, source, base
        cdef bint ok
        if isinstance(document, dict):
            source = _utf8(json.dumps(document))
            base = _utf8("" if directory is None else directory)
            with nogil:
                ok = self._runner.openText(source, base, message)
        else:
            if directory is not None:
                raise TypeError("directory is for a document given as a dict")
            if not os.path.isfile(document):
                raise FileNotFoundError(f"no composition document at {document}")
            source = _utf8(document)
            with nogil:
                ok = self._runner.openFile(source, message)
        if not ok:
            self._reported = True
            raise self._problem(message.decode("utf-8", "replace"))

    def step(self) -> bool:
        """Take one step and record it.

        :returns: whether there are more steps to take.
        :raises CompositionError: when a component or a writer failed.
        """
        cdef bint more
        with nogil:
            more = self._runner.runner.step()
        if not more:
            self._check()
        return more

    def run(self) -> RunResult:
        """Take every step that is left and finish the run.

        :raises CompositionError: when the run failed. What was recorded
            until then is complete and readable, with its manifest.
        """
        with nogil:
            self._runner.runner.run()
        if self._raised is not None:
            self._reported = True
        self._reraise()
        self._check()
        return self._result()

    def finish(self) -> RunResult:
        """Finish the components, close the files and write the manifest. A
        run finished before its end is recorded as stopped."""
        with nogil:
            self._runner.runner.finish()
        self._check()
        return self._result()

    def stop(self):
        """Stop the run after the step it is in. Safe from any thread."""
        self._runner.runner.requestStop()

    cdef object _check(self):
        """Raises the run's failure, once."""
        if (self._runner.runner.status() == RunStatus.Failed
                and not self._reported):
            self._reported = True
            raise self._problem(self.errors)

    cdef object _result(self):
        manifest = textOf(self._runner.runner.manifestPath()).decode("utf-8")
        return RunResult(self.status, self.steps,
                         Path(manifest) if manifest else None, self.components)

    @property
    def status(self) -> str:
        """``"completed"``, ``"stopped"`` or ``"failed"``: how the run ended,
        once it is finished."""
        return runStatusName(self._runner.runner.status()).decode("utf-8")

    @property
    def steps(self) -> int:
        """The number of steps taken."""
        return self._runner.runner.stepCount()

    @property
    def progress(self) -> Progress:
        """How far the run has come."""
        return _progress_of(self._runner.runner.progress())

    @property
    def errors(self) -> list:
        """What went wrong; empty for a run that did not fail."""
        return _texts(self._runner.runner.errors())

    @property
    def components(self) -> dict:
        """The components by id, as loaded or as given."""
        return self._components(self._runner.runner.initializer())

    @property
    def workflow(self):
        """The workflow that takes the steps, or ``None`` before
        :meth:`open`."""
        workflow = wrap_workflow(self._runner.runner.workflow())
        return None if workflow is None else owned_by(workflow, self)


cdef object _progress_of(const RunProgress& state):
    return Progress(state.step,
                    state.time if isfinite(state.time) else None,
                    state.fraction if isfinite(state.fraction) else None)


cdef cbool _show(void* self, const RunProgress& state) noexcept with gil:
    cdef CompositionRunner runner = <CompositionRunner>self
    try:
        PyErr_CheckSignals()
        return (runner._progress is None
                or runner._progress(_progress_of(state)) is not False)
    except BaseException as error:
        runner._raised = error
        return False


def run(document, components=(), *, instances=None, output=None,
        progress=None, double interval=0.1, directory=None) -> RunResult:
    """Run a composition document from start to end.

    ::

        result = run("composition.json", components="plugins/", output="out/")

    :param document: the path of a ``.json``, ``.yaml`` or ``.yml`` document,
        or the document itself as a ``dict``.
    :param directory: where the relative paths of a ``dict`` start from.

    The other parameters are those of :class:`CompositionRunner`.

    :raises CompositionError: when the document could not be applied or the
        run failed, with the components' own messages.
    """
    runner = CompositionRunner(components, instances=instances, output=output,
                               progress=progress, interval=interval)
    runner.open(document, directory)
    return runner.run()


@cython.no_gc_clear
cdef class ModelInitializer(_Host):
    """Applies a composition document without running it.

    Creates, configures and connects the components. ``workflow``,
    ``writers`` and ``run`` are only read; :class:`CompositionRunner` acts on
    them. The connections last as long as this object or one of its
    components, unless the component is given to another composition. When a
    component is written in Python, they end with this object: keep it.

    :param components: as for :class:`CompositionRunner`.
    :param instances: as for :class:`CompositionRunner`.
    """

    cdef PythonInitializer* _initializer

    def __cinit__(self, components=(), *, instances=None):
        self._take(components, instances)
        self._initializer = new PythonInitializer(<void*>self, _resolve)

    def __dealloc__(self):
        del self._initializer

    cdef void _disconnect(self) noexcept:
        self._initializer.disconnect()

    def initialize(self, document, directory=None):
        """Apply a document, given as for :meth:`CompositionRunner.open`.

        :raises CompositionError: with the components' own messages.
        """
        cdef string message, source, base
        cdef bint ok
        if isinstance(document, dict):
            source = _utf8(json.dumps(document))
            base = _utf8("" if directory is None else directory)
            with nogil:
                ok = self._initializer.openText(source, base, message)
        else:
            if directory is not None:
                raise TypeError("directory is for a document given as a dict")
            if not os.path.isfile(document):
                raise FileNotFoundError(f"no composition document at {document}")
            source = _utf8(document)
            with nogil:
                ok = self._initializer.openFile(source, message)
        if not ok:
            raise self._problem(message.decode("utf-8", "replace"))
        self._stay_with_components()

    cdef void _stay_with_components(self) except *:
        cdef CppModelComponentWrapper component
        cdef _Composed composed
        # The C++ side of a component written in Python refers to it where the
        # garbage collector does not see it, so the cycle would never end.
        if not all(isinstance(given, CppModelComponentWrapper)
                   for given in self._given.values()):
            return
        for instance in self._instances:
            component = <CppModelComponentWrapper>instance
            if isinstance(component._owner, _Composed):
                composed = <_Composed>component._owner
            else:
                composed = _Composed()
                composed.owner = component._owner
                component._owner = composed
            composed.initializer = {"initializer": self}

    @property
    def components(self) -> dict:
        """The components by id, in the document's order."""
        return self._components(self._initializer.initializer)

    @property
    def document(self) -> dict:
        """The document as it was understood, with defaults filled in."""
        return json.loads(specText(self._initializer.initializer).decode("utf-8"))

    def serialize(self) -> dict:
        """The composition as a document again, with the arguments and
        connections the components have now."""
        cdef string message
        cdef string text = self._initializer.serialize(
            idsOf(self._initializer.initializer), message)
        if text.empty():
            raise CompositionError(message.decode("utf-8", "replace"))
        return json.loads(text.decode("utf-8"))


# ---------------------------------------------------------------------------
# Workflows
# ---------------------------------------------------------------------------
# A workflow object is one of hydrocouple's wrappers that owns an SDK workflow.
# The root wrapper class refuses to be created from Python, so the two classes
# are Python ones whose __new__ comes through here.

cdef object _new_workflow(object cls, IWorkflowComponent* workflow):
    cdef unique_ptr[IWorkflowComponent] owned
    owned.reset(workflow)
    cdef CppWorkflowComponentWrapper wrapper = (
        CppWorkflowComponentWrapper.__new__(cls, wrap_token()))
    wrapper._ptr = workflow
    wrapper._owned.swap(owned)
    bind_identity(wrapper, <IIdentity*>workflow)
    return wrapper


class TimeSteppedWorkflow(CppWorkflowComponentWrapper):
    """Updates every component once per step, providers before consumers.

    Add the components, :meth:`initialize`, connect them, :meth:`validate` and
    :meth:`prepare`; then :meth:`update` until the status is ``Done``, and
    :meth:`finish`. Components written in Python can be added too.
    """

    def __new__(cls, str id="workflow"):
        return _new_workflow(
            cls, <IWorkflowComponent*>new _CppTimeStepped(_utf8(id)))

    @property
    def iterations_per_group(self) -> int:
        """How many times a group of components that feed each other is
        updated per step; 1 uses their values of the step before."""
        return asTimeStepped(
            (<CppWorkflowComponentWrapper>self)._ptr).iterationsPerGroup()

    @iterations_per_group.setter
    def iterations_per_group(self, int iterations):
        if iterations < 1:
            raise ValueError("iterations_per_group must be at least 1")
        asTimeStepped((<CppWorkflowComponentWrapper>self)._ptr
                      ).setIterationsPerGroup(iterations)

    @property
    def schedule(self) -> list:
        """The order of the updates, as groups of components; a group of more
        than one is a feedback loop. Empty before :meth:`prepare`."""
        cdef vector[vector[IModelComponent*]] groups = asTimeStepped(
            (<CppWorkflowComponentWrapper>self)._ptr).schedule()
        members = self.model_components
        result = []
        for i in range(groups.size()):
            group = []
            for j in range(groups[i].size()):
                for member in members:
                    if (<CppModelComponentWrapper>member)._ptr == groups[i][j]:
                        group.append(member)
            result.append(group)
        return result


class PullDrivenWorkflow(CppWorkflowComponentWrapper):
    """Updates only what one input asks for: :attr:`trigger` pulls its
    provider, which pulls its own, up the chain.

    Used like :class:`TimeSteppedWorkflow`, with the trigger set before
    :meth:`validate`.
    """

    _trigger = None

    def __new__(cls, str id="workflow"):
        return _new_workflow(
            cls, <IWorkflowComponent*>new _CppPullDriven(_utf8(id)))

    @property
    def trigger(self):
        """The input, furthest downstream, that starts each step."""
        return self._trigger

    @trigger.setter
    def trigger(self, item):
        cdef IInput* input = NULL
        if item is not None:
            if isinstance(item, CppComponentDataItemWrapper):
                input = asInput((<CppComponentDataItemWrapper>item)._ptr)
            if input == NULL:
                raise TypeError(f"expected an input of one of the workflow's "
                                f"components, got {type(item).__name__}")
        asPullDriven((<CppWorkflowComponentWrapper>self)._ptr).setTrigger(input)
        self._trigger = item
