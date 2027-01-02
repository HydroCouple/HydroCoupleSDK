# SPDX-License-Identifier: MIT
# Copyright (c) 2014-2026 Caleb Buahin
"""The linear reservoir of the guide's first component, in Python:
dS/dt = I - k S with the outflow Q = k S. It prints what the C++ one does."""

from math import exp

from hydrocouplesdk.component import ModelComponent, Quantity, Unit


#! [component]
class LinearReservoir(ModelComponent):
    def __init__(self, id="reservoir"):
        super().__init__(id, caption="Linear reservoir")
        per_second = Unit("1/s", time=-1)
        self.k = self.add_argument("recession_constant", 1e-3,
                                   Quantity("Recession constant", per_second))
        self.initial = self.add_argument("initial_storage", 0.0,
                                         Quantity.volume_in_cubic_meters())
        self.dt = self.add_argument("time_step", 600.0, Quantity.time_in_seconds())
        self.duration = self.add_argument("duration", 86400.0, Quantity.time_in_seconds())

    def on_initialize(self):
        if not self.k.value > 0:
            raise ValueError("recession_constant must be positive (1/s), "
                             f"got {self.k.value}")
        if not 0 < self.dt.value <= self.duration.value:
            raise ValueError("time_step must be positive and no longer than duration")
        self.inflow = self.add_input("inflow", 1, Quantity.flow_in_cms())
        self.outflow = self.add_output("outflow", 1, Quantity.flow_in_cms())
        self.storage = self.add_output("storage", 1, Quantity.volume_in_cubic_meters())

    def on_prepare(self):
        self.time = 0.0
        self.storage.values = self.initial.value
        self.outflow.values = self.k.value * self.storage.values

    def on_update(self):
        k, dt = self.k.value, self.dt.value
        equilibrium = self.inflow.values / k
        self.storage.values = equilibrium + (self.storage.values - equilibrium) * exp(-k * dt)
        self.outflow.values = k * self.storage.values
        self.time += dt
        return self.time + 0.5 * dt >= self.duration.value
#! [component]


def main():
    #! [run]
    reservoir = LinearReservoir()
    reservoir.initial.value = 1000.0   # m3
    reservoir.duration.value = 7200.0  # s: 12 steps
    reservoir.initialize()
    reservoir.inflow.values[:] = 0.5   # m3/s: no provider is connected
    reservoir.validate()
    reservoir.prepare()

    print(f"{'t (s)':>8} {'S (m3)':>12} {'Q (m3/s)':>12} {'exact S':>12}")
    while reservoir.status.name != "Done":
        reservoir.update()
        exact = 500.0 + 500.0 * exp(-1e-3 * reservoir.time)
        print(f"{reservoir.time:8.0f} {reservoir.storage.values[0]:12.4f} "
              f"{reservoir.outflow.values[0]:12.6f} {exact:12.4f}")
    reservoir.finish()
    #! [run]

    #! [failure]
    rejected = LinearReservoir()
    rejected.k.value = -1.0
    try:
        rejected.initialize()
    except ValueError as error:
        print(f"{rejected.status.name}: {error}")
    for entry in rejected.errors():
        print(f"  error: {entry.message}")
    #! [failure]


if __name__ == "__main__":
    main()
