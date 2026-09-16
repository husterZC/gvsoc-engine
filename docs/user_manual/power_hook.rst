Power and temperature hook
==========================

GVSoC can periodically exchange modeled component power for temperatures with
an architecture-provided executable. The engine knows nothing about floorplans
or thermal simulators. Those details remain behind a versioned JSON protocol,
so an architecture can connect GVSoC to 3D-ICE or to any other thermal model.

Enabling the hook
-----------------

The executable is invoked directly, without a shell. A typical invocation is::

  gvrun --target TARGET \
    --power-hook-executable /absolute/path/to/power_hook.py \
    --power-hook-config /absolute/path/to/architecture.json \
    --power-hook-interval-ps 100000000 \
    --power-hook-request-file run/power_hook_request.json \
    --power-hook-response-file run/power_hook_response.json \
    --power-hook-trace-file run/power_hook_trace.jsonl \
    run

Enabling the hook also enables power modeling and selects a launcher containing
the power instrumentation. ``--power-hook-config`` is passed unchanged to the
executable. GVSoC does not parse it.

The engine invokes the executable as::

  EXECUTABLE --phase PHASE --request REQUEST --response RESPONSE --config CONFIG

The executable must terminate successfully and publish ``RESPONSE`` before it
exits. It should publish the file atomically, for example by renaming a complete
temporary file.

Protocol version 1
------------------

Each request and response contains this protocol discriminator::

  "protocol": {"name": "gvsoc-power-hook", "version": 1}

The ``init`` request is issued at simulation time zero and has no component
samples::

  {
    "protocol": {"name": "gvsoc-power-hook", "version": 1},
    "phase": "init",
    "temperature_unit": "celsius",
    "config_file": "/path/to/architecture.json",
    "window": {"start_ps": 0, "end_ps": 0},
    "components": []
  }

The init response declares the exact, architecture-selected GVSoC component
paths and their initial temperatures::

  {
    "protocol": {"name": "gvsoc-power-hook", "version": 1},
    "phase": "init",
    "temperature_unit": "celsius",
    "temperatures": [
      {"path": "/chip/cluster_0/redmule", "temperature_c": 26.85}
    ]
  }

Paths must resolve exactly. Wildcards, duplicate paths, and non-finite
temperatures are rejected. A sampled component represents its complete
subtree. Architecture configurations should therefore avoid selecting both an
ancestor and its descendant when their powers would later be summed.

An init temperature entry may additionally specify ``"voltage_v": 0.7``.
This optional field sets a finite, strictly positive voltage recursively on
that subtree before the initial temperature is applied. It is only accepted
at initialization; omission preserves the existing voltage. Fractional volts
are retained. This is an additive protocol-v1 extension, not a DVFS interface.

After each complete interval, an ``update`` request reports average dynamic,
leakage, and total power in watts, as well as the temperature used by the power
model during that interval::

  {
    "protocol": {"name": "gvsoc-power-hook", "version": 1},
    "phase": "update",
    "temperature_unit": "celsius",
    "config_file": "/path/to/architecture.json",
    "window": {"start_ps": 0, "end_ps": 100000000},
    "components": [
      {
        "path": "/chip/cluster_0/redmule",
        "scope": "subtree",
        "dynamic_w": 0.42,
        "leakage_w": 0.03,
        "total_w": 0.45,
        "temperature_c": 26.85
      }
    ]
  }

The update response uses the same shape as the init response. Every response
must explicitly declare ``"temperature_unit": "celsius"``. It may omit a
declared component to retain that component's previous temperature, but it may
not introduce an undeclared path. Returned temperatures are applied
parent-first and recursively; a more-specific child response therefore wins
over an ancestor response.

At shutdown, GVSoC sends one ``final`` request. It contains the remaining
partial interval when there is one. The response is validated but deliberately
not applied because simulation has ended.

The request file is atomically replaced before each invocation.
``--power-hook-trace-file`` records every request as JSON Lines and is useful
for reproducibility.

Reading temperature
-------------------

Models can call ``BlockPower::get_temperature()``. A socket-proxy client can
read the same value in Celsius with::

  temperature = proxy.get_component_temperature("/chip/cluster_0/redmule")

Recursive ``temperature_set_all()`` updates this value even for components
without local power sources.
