Overview
========

``xpu-smi`` is the command-line interface for Intel(R) XPU Manager.
It is built on top of the Intel Level-Zero driver stack and provides local GPU
management for Intel(R) Arc Pro Series GPUs.

Global Options
--------------

These options are available at the top level (without a subcommand), except
``--timeout``, which applies to every command and may appear anywhere on the command line:

.. option:: -h, --help

   Print the help message and exit.

.. option:: -v, --version

   Display version information, including CLI version, build ID, and Level Zero version.

.. option:: --list-gpus

   Print one line per GPU (index, name, UUID) and exit.

.. option:: --all

   In the default output, also list the idle runtime contexts a multi-GPU process holds
   on GPUs it is not using, as ``xpu-smi ps --all`` does. Can be combined with ``--loop``.

.. option:: --query-gpu=<fields>

   Single-shot or looping per-field query. ``<fields>`` is a comma-separated list of
   field names (e.g. ``temperature.gpu,power.draw``). Run ``xpu-smi --query-gpu`` with
   no fields to list all available field names.

   Related options used with ``--query-gpu``:

   .. option:: --id <n>, --device <n>

      Select GPU by index or PCI BDF address.

   .. option:: --loop[=<sec>]

      Repeat query every ``<sec>`` seconds (default: ``1``).

   .. option:: --loop-ms=<ms>

      Repeat query every ``<ms>`` milliseconds. Takes precedence over ``--loop``.

   .. option:: --count=<n>, -c <n>

      Cap the number of loop iterations. Default: infinite.

   .. option:: --format=<spec>

      Output format: ``csv[,noheader][,nounits]``.

   .. option:: -f <path>, --file=<path>

      Redirect output to a file instead of stdout.

.. option:: --timeout=<sec>, --timeout <sec>

   Abort if ``xpu-smi`` makes no progress for ``<sec>`` seconds, for example because a driver
   call does not return. Without the option the timeout is ``60`` seconds, plus ``5`` for each
   GPU on Linux: driver initialization and the firmware fields of ``--query-gpu`` and ``dump``
   handle one GPU after another, so they take longer on a host with more GPUs. ``0`` turns the
   timeout off; the maximum is ``86400``. Time spent waiting between samples (``--loop``, ``dump -i``, ``stats``)
   does not count, so long-running loops are not affected.

   After half the timeout without progress, a warning on stderr names the phase that is
   stuck (for example ``driver init``) and how many seconds remain. On timeout, ``xpu-smi``
   restores the terminal, prints the phase and one line per thread to stderr, and exits
   with code ``124``.

   The timeout is suspended while firmware is being written (``updatefw``) and while a GPU
   is being reset (``config --reset``, ``config --coldreset``, ``amc --gpureset``): a flash
   can take several minutes and a reset about one, and interrupting either can leave the
   card unusable or off the PCI bus. It starts again, with the full timeout, once the
   operation ends.

Level Zero initialization
-------------------------

The compute runtime
~~~~~~~~~~~~~~~~~~~

``xpu-smi`` reads the GPUs through Sysman alone, except where a value has no Sysman source. Those
commands also initialize the Level Zero compute runtime (``zeInit``), but open no command queue
and submit no work to the GPU:

- the EU metrics (OA metric streams): the EU fields (``eu.active``, ``eu.stall``, ``eu.idle``) of
  ``--query-gpu`` and ``dump``, ``stats --eu``, and ``ps``
- the P2P matrix: ``topology --p2p`` (``n``, fabric, comes from Sysman)
- core device properties: ``ip_version``, and in ``discovery``, ``query``, ``config`` and the
  default view the number of EUs, the physical EU SIMD width, the maximum memory allocation size,
  the free memory size, the memory type when Sysman cannot name it, and the ECC state when
  Sysman cannot read it

``xpu-smi`` refuses the EU stall stream the metrics library opens on every GPU to check IP
sampling support; this is a workaround for prerelease firmware and drivers. The OA stream itself
is unaffected. ``config --reset`` never initializes the compute runtime on a device it is about
to reset.

If the compute runtime cannot be initialized, values only it reports read ``N/A (needs zeInit)``
in text output and plain ``N/A`` in comma-separated and JSON output (``null`` in ``query --json``).

Privileges
~~~~~~~~~~

Which privilege a read needs depends on the kernel, the kernel driver and the container engine,
so ``xpu-smi`` does not predict it: every read is attempted, and the kernel decides. When EU
metrics or VF engine utilization come back empty, a notice on stderr names the privileges that
may be missing. Only creating or removing VFs and ``config --coldreset`` are refused up front
without root or membership of the ``xpum`` group.

Text reports also name a missing permission where it is certain, e.g.
``N/A (requires CAP_SYS_ADMIN)`` for the PCIe link in ``discovery -d``; comma-separated and JSON
output show plain ``N/A``.

Tracing Level Zero calls
~~~~~~~~~~~~~~~~~~~~~~~~

Set ``XPU_SMI_L0_LOADER_API_TRACE`` to have the Level Zero loader write every ``ze*``, ``zes*`` and ``zet*``
call ``xpu-smi`` makes to stderr, with its arguments and result:

.. code-block:: text

   $ XPU_SMI_L0_LOADER_API_TRACE=errors xpu-smi query -d 0
   [xpu-smi] 0000:03:00.0: zes device handle 0x58121930c8a8, ze device handle 0x5812194ec1c8
   [...] [trace] ERROR (ZE_RESULT_ERROR_NOT_AVAILABLE) in zesFanGetConfig(hFan=0x7b883c014b68, ...)

- ``1`` or ``all``: every call, and its result once it returns. A call that never returns is the
  last one logged without a result.
- ``errors``: every call as it starts, and a result only for calls that did not return
  ``ZE_RESULT_SUCCESS``. The loader cannot leave out the calls that succeed, but this halves the
  output.
- ``0`` or unset: nothing. The loader does not load the layer that traces, so the trace costs
  nothing when off.

The loader identifies devices only by handle, so ``xpu-smi`` prints which handles belong to which
PCI address. ``xpu-smi`` sets the loader's own variables (``ZE_ENABLE_VALIDATION_LAYER=1``,
``ZEL_ENABLE_LOADER_LOGGING=1``, ``ZEL_LOADER_LOGGING_LEVEL=trace``, ``ZEL_LOADER_LOG_CONSOLE=1``
and ``ZEL_LOADER_LOGGING_ENABLE_SUCCESS_PRINT``) before it initializes Level Zero. Any of them that
is already set is left alone, so ``ZEL_LOADER_LOG_FILE`` or ``ZEL_LOADER_LOG_DIR`` together with
``ZEL_LOADER_LOG_CONSOLE=0`` write the trace to a file instead. Parameter validation stays off, so
a traced run makes the same calls with the same results as an untraced one. Tracing needs a loader
with the logging validation layer (1.32 and later are known to have it); older loaders ignore
the variables. To see why the driver failed a Sysman call, add the compute runtime's
``NEOReadDebugKeys=1 PrintDebugMessages=1``.

Synopsis
--------

.. code-block:: text

   xpu-smi [Options]
   xpu-smi [--all] [--loop[=<sec>]|--loop-ms=<ms>] [--count=<n>]
   xpu-smi -v
   xpu-smi -h
   xpu-smi --list-gpus
   xpu-smi --query-gpu=<fields> [--id <n>] [--loop[=<sec>]|--loop-ms=<ms>] [--count=<n>] [--format=csv[,...]]
   xpu-smi <command> [command-options]
   xpu-smi [--timeout=<sec>] ...

Default Output
--------------

Running ``xpu-smi`` with no arguments displays a GPU status summary of all detected devices,
followed by the processes using them.

``Name`` is the device name the driver reports, without the words that every Intel device
name shares: the trademark signs, a leading ``Intel`` (kept when only ``Graphics`` or ``GPU``
would be left), a ``Data Center GPU`` prefix and a trailing ``Graphics`` or ``GPU`` after the
model number. So ``Intel(R) Arc(TM) Pro B60 Graphics`` shows as ``Arc Pro B60``, and a name
still too long for the column wraps at a space. A driver
that has no product name for a device reports ``Intel(R) Graphics [0x<PCI device ID>]``, shown as
``Graphics [0x<PCI device ID>]``; a newer driver may name it. :doc:`discovery` and
``--query-gpu=name`` show the full name.

``GPU-Util`` is the utilization of the busiest engine on the device: the fraction of the
sample window during which that engine was executing work. It is not the average across
all engines — a workload that saturates the compute engine while leaving the media and
copy engines idle reports close to 100%, because the compute engine is the bottleneck.
Use :doc:`stats` for the per-engine-class breakdown behind that figure.

.. note::

   Engine utilization is read from the GPU's busyness counters, which the kernel exposes
   only to callers holding ``CAP_PERFMON`` (or ``CAP_SYS_ADMIN`` on older kernels).
   ``GPU-Util`` shows ``N/A`` when they are inaccessible — typically an unprivileged user,
   or a container started without the capability. Add it with
   ``docker run --cap-add=PERFMON ...``, or run the container privileged. ``N/A`` means
   "not measurable here", as opposed to ``0%``, which means the engines were idle.

Command Categories
------------------

.. list-table::
   :widths: 20 15 15 50
   :header-rows: 1

   * - Command
     - Linux
     - Windows
     - Description
   * - :doc:`discovery`
     - Yes
     - Yes
     - Discover GPU devices and display device properties
   * - :doc:`topology`
     - Yes
     - Yes
     - Display system topology and CPU/GPU connectivity
   * - :doc:`stats`
     - Yes
     - Yes
     - Display GPU performance statistics
   * - :doc:`dump`
     - Yes
     - Yes
     - Continuously dump raw GPU telemetry to stdout or file
   * - :doc:`health`
     - Yes
     - No
     - Check GPU component health status
   * - :doc:`config`
     - Yes
     - Yes
     - Get and change GPU settings
   * - :doc:`updatefw`
     - Yes
     - Yes
     - Update GPU firmware (GFX, FDO, GFX_DATA, OP_CODE, OP_DATA, AMC, COMPOSITE)
   * - :doc:`amc`
     - Yes
     - No
     - AMC (Add-in Card Management Controller) operations
   * - :doc:`vgpu`
     - Yes
     - No
     - Create and manage virtual GPUs (SR-IOV)
   * - :doc:`ps`
     - Yes
     - No
     - List processes using GPU resources
   * - :doc:`crashlog`
     - Yes
     - No
     - Manage Intel Crash Log collection via the ``iclg`` utility
   * - :doc:`log`
     - Yes
     - No
     - Collect GPU debug logs

Output Formats
--------------

Most commands support two output formats:

- **Text** (default): Human-readable tabular output
- **JSON** (``-j`` / ``--json``): Machine-readable JSON, suitable for scripting and automation
- **XML** (``topology -f <file>``): System topology exported as an XML file (see :doc:`topology`)

Device Identification
---------------------

Most commands accept a device identifier via ``-d`` / ``--device`` / ``--id`` (subcommands) or ``--device`` / ``--id`` (``--query-gpu``). Devices can be
addressed by either:

- **Device ID**: An integer index assigned by the driver (e.g., ``0``, ``1``)
- **PCI BDF address**: Bus/Device/Function notation (e.g., ``0000:4d:00.0``)

A comma-separated list combining either form selects multiple devices in a
single invocation (e.g., ``-d 0,1,4`` or ``-d 0,0000:4d:00.0``). Most
subcommands that accept ``--device`` parse this list; duplicate entries are
de-duplicated and the requested order is preserved. Some operations still
require a single device or behave differently for multiple devices:

- ``amc`` operates on a single device only and does not accept a list.
- ``config --reset`` / ``config --coldreset`` act on a single device.
- ``health`` produces separate per-device output only when ``--list`` is used.

Refer to each subcommand's page for its exact device-selection behavior.

--query-gpu Field Reference
----------------------------

``--query-gpu`` accepts a comma-separated list of field names. Fields are grouped by
metric category. Run ``xpu-smi --query-gpu`` with no argument to print the live list.

**Metric Groups (for** ``--metrics`` **)**

.. list-table::
   :widths: 18 10 72
   :header-rows: 1

   * - Group Name
     - Shortcut
     - Description
   * - ``IDENTITY``
     - —
     - Device identity fields (name, index, UUID, serial, driver/vbios version, PCI IDs)
   * - ``MEMORY``
     - ``m``
     - Memory total/used/free, read/write bandwidth, bandwidth utilization
   * - ``UTILIZATION``
     - ``u``
     - GPU, compute, render, media, copy engine utilization (%)
   * - ``TEMPERATURE``
     - ``p``
     - GPU core, memory and composite temperatures, configured throttle/shutdown thresholds. Shortcut ``p`` also enables POWER.
   * - ``POWER``
     - ``p``
     - Card- and package-domain power draw, energy counters, power limits. Shortcut ``p`` also enables TEMPERATURE.
   * - ``CLOCK``
     - ``c``
     - Current and max graphics/media clock frequencies, throttle reason
   * - ``PCI``
     - ``t``
     - PCIe link gen/width (max and current), TX/RX throughput, replay counter
   * - ``ECC``
     - ``e``
     - ECC mode, corrected/uncorrected error counts, RAS error categories
   * - ``EU_ARRAY``
     - ``x``
     - EU active/stall/idle percentages (Intel Xe only)
   * - ``FAN``
     - ``f``
     - Fan speed (%)
   * - ``COMPUTE``
     - —
     - Scheduler mode
   * - ``PERFORMANCE``
     - —
     - Whether each clock throttle reason is active
   * - ``SUPPORTED_CLOCKS``
     - —
     - GPU clocks the frequency range can be set to
   * - ``ALL``
     - —
     - All metrics from all groups

Multi-char combos expand character-by-character (e.g. ``pu`` = POWER + TEMPERATURE + UTILIZATION, ``put`` adds PCI, ``pum`` adds MEMORY).

**Available Field Names**

.. list-table::
   :widths: 42 12 46
   :header-rows: 1

   * - Field
     - Unit
     - Description
   * - ``timestamp``
     - —
     - Sample timestamp
   * - ``name`` (alias: ``gpu_name``)
     - —
     - GPU device name
   * - ``index``
     - —
     - GPU device index
   * - ``uuid``
     - —
     - GPU UUID
   * - ``serial``
     - —
     - Serial number
   * - ``driver_version``
     - —
     - Level Zero user-mode driver version string
   * - ``kernel_driver_version``
     - —
     - Kernel-mode driver release version (``modinfo`` ``version``) for the
       out-of-tree driver installed via DKMS, or the kernel version marked as
       in-tree (e.g. ``6.8.0-45 (in-tree)``) for the in-tree driver. The key is
       omitted when neither is available, as on Windows
   * - ``vbios_version``
     - —
     - GFX firmware version (shown as GFX Firmware Version in the query report)
   * - ``pci.bus_id``
     - —
     - PCI BDF address
   * - ``ip_version``
     - —
     - Graphics IP version, in hex; identifies the architecture and stepping
   * - ``pci.device_id``
     - —
     - PCI device ID
   * - ``pci.base_class``
     - —
     - PCI base class code, in hex: ``0x03`` display controller, ``0x12`` processing accelerator
   * - ``pci.sub_class``
     - —
     - PCI subclass code, in hex
   * - ``recovery_action``
     - —
     - What the device needs to keep working: ``None``, ``Reset``, or ``Reset to repair``
   * - ``pci.sub_device_id``
     - —
     - PCI subsystem device ID (Linux only)
   * - ``temperature.gpu``
     - C
     - GPU core temperature
   * - ``temperature.memory``
     - C
     - Memory temperature
   * - ``temperature.composite``
     - C
     - Composite temperature
   * - ``temperature.gpu.threshold.throttle``
     - C
     - Configured GPU core temperature at which the clock is throttled
   * - ``temperature.gpu.threshold.shutdown``
     - C
     - Configured GPU core temperature at which the device shuts down
   * - ``temperature.gpu.max``
     - C
     - Highest temperature the driver says the GPU sensor can operate at
   * - ``temperature.gpu.tlimit``
     - C
     - Degrees the GPU core is below the temperature at which its clock is throttled (``temperature.gpu.threshold.throttle`` minus ``temperature.gpu``); negative above it
   * - ``temperature.memory.max``
     - C
     - Highest temperature the driver says the memory sensor can operate at
   * - ``temperature.memory.threshold.throttle``
     - C
     - Configured memory temperature at which the clock is throttled
   * - ``power.draw``
     - W
     - Card-domain power draw, averaged over the sampling interval
   * - ``power.draw.gpu``
     - W
     - Package-domain power draw, averaged over the sampling interval. ``N/A`` on devices
       that expose no package power domain
   * - ``power.draw.instant``
     - W
     - Card-domain power draw at this moment, as the driver reports it; needs a runtime and loader
       that support it, and root on CRI
   * - ``power.limit``
     - W
     - Current power limit, from ``zesPowerGetLimitsExt2()`` on the first device-level power
       domain that reports a limit above 0. Where the driver does not support that call, the
       ``zesPowerGetLimitsExt()`` limit of the card domain: the sustained limit where the domain
       reports one, otherwise the burst limit. N/A when the driver cannot read it
   * - ``power.limit.requested``
     - W
     - Requested power limit, read the same way as ``power.limit``: ``zesPowerGetLimitsExt2()``,
       otherwise the card-domain ``zesPowerGetLimitsExt()`` limit
   * - ``power.limit.default``
     - W
     - Default power limit from device properties
   * - ``power.limit.min``
     - W
     - Lowest power limit that can be set, from device properties
   * - ``power.draw.memory.instant``
     - W
     - Memory-domain power draw at this moment, on devices with a memory power domain
   * - ``power.limit.burst``
     - W
     - Burst power limit (PL2), on devices that report one
   * - ``power.limit.peak``
     - W
     - Peak power limit (PL4), on devices that report one
   * - ``power.max_limit``
     - W
     - Maximum power limit
   * - ``energy.consumed``
     - J
     - Cumulative card-domain energy counter; the energy counterpart of ``power.draw``
   * - ``energy.consumed.gpu``
     - J
     - Cumulative package-domain energy counter; the energy counterpart of ``power.draw.gpu``.
       ``N/A`` on devices that expose no package power domain
   * - ``utilization.gpu``
     - %
     - Overall GPU utilization: the busiest engine on the device
   * - ``utilization.compute``
     - %
     - Compute engine utilization
   * - ``utilization.render``
     - %
     - Render engine utilization
   * - ``utilization.media``
     - %
     - Media engine utilization
   * - ``utilization.video``
     - %
     - Busiest video decode/encode engine; one engine class does both on Linux, so they are not
       reported apart
   * - ``utilization.video_enhancement``
     - %
     - Busiest video enhancement engine (scaling, color conversion)
   * - ``utilization.copy``
     - %
     - Copy engine utilization
   * - ``utilization.memory``
     - %
     - Memory bandwidth utilization
   * - ``memory.total``
     - MiB
     - Total memory
   * - ``memory.reserved``
     - MiB
     - Memory the driver keeps back: installed size minus ``memory.total``; included in
       ``memory.used``
   * - ``memory.used``
     - MiB
     - Used memory
   * - ``memory.free``
     - MiB
     - Free memory
   * - ``memory.read.bandwidth``
     - kB/s
     - Memory read bandwidth
   * - ``memory.write.bandwidth``
     - kB/s
     - Memory write bandwidth
   * - ``memory.bandwidth.utilization``
     - %
     - Memory bandwidth utilization
   * - ``clocks.throttle_time``
     - us
     - Time the GPU clock has been held back by any throttle reason; the Linux runtime does not count it
   * - ``performance.factor.compute``
     - —
     - Performance factor (0-100) of the compute engines; 50 is balanced
   * - ``performance.factor.media``
     - —
     - Performance factor (0-100) of the media engines; 50 is balanced
   * - ``clocks.current.graphics`` (alias: ``clocks.current.sm``)
     - MHz
     - Current graphics/SM clock
   * - ``clocks.current.media`` (alias: ``clocks.current.video``)
     - MHz
     - Current media/video clock
   * - ``clocks.max.graphics`` (alias: ``clocks.max.sm``)
     - MHz
     - Max graphics clock
   * - ``clocks.max.media`` (alias: ``clocks.max.video``)
     - MHz
     - Max media clock
   * - ``clocks.max.memory`` (alias: ``clocks.max.mem``)
     - MHz
     - Max memory clock
   * - ``clocks.supported.graphics``
     - MHz
     - GPU core clocks the minimum and maximum of ``config --frequencyrange`` can be set
       to: ``low-high step N`` when evenly spaced, otherwise a ``;`` separated list. The GPU
       cannot be pinned to one of them, and there is no list for the memory clock, which
       cannot be set
   * - ``clocks.requested.graphics``
     - MHz
     - GPU core clock the driver last requested from the hardware
   * - ``clocks.throttle.reason``
     - —
     - Active clock throttle reason flags
   * - ``clocks.event_reasons.<reason>``
     - —
     - Whether one throttle reason is active (``Active`` or ``Not Active``). One field per
       reason: ``thermal_limit``, ``average_power_cap``, ``burst_power_cap``, ``current_limit``,
       ``psu_alert``, ``sw_range``, ``hw_range``, ``voltage``, ``thermal_alert``, ``power_alert``
   * - ``pcie.link.gen.max``
     - —
     - Maximum PCIe generation
   * - ``pcie.link.gen.current``
     - —
     - Current PCIe generation
   * - ``pcie.link.width.max``
     - —
     - Maximum PCIe link width
   * - ``pcie.link.width.current``
     - —
     - Current PCIe link width
   * - ``pci.bar.memory.size``
     - MiB
     - Size of the device's largest memory BAR, the window through which the host reaches its local memory
   * - ``pci.bar.memory.cpu_visible``
     - MiB
     - CPU visible (BAR1) size of device local memory, at most the device memory; needs an extensions build and a runtime with the experimental CPU visible memory extension
   * - ``pci.bar.memory.used``
     - MiB
     - Device local memory in use through the CPU visible (BAR1) window; needs an extensions build and a runtime with the experimental CPU visible memory extension
   * - ``pci.bar.memory.free``
     - MiB
     - ``pci.bar.memory.cpu_visible`` minus ``pci.bar.memory.used``; same requirements
   * - ``pci.bar.resizable``
     - —
     - Resizable BAR on that BAR: ``Enabled`` or ``Disabled``; reading it needs ``CAP_SYS_ADMIN``
   * - ``pcie.link.gen.host_max``
     - —
     - Maximum PCIe generation of the root port the device is under (Linux); a switch in between can limit the link further
   * - ``pcie.link.width.host_max``
     - —
     - Maximum PCIe link width of the root port the device is under (Linux)
   * - ``pcie.atomic.completer``
     - —
     - PCIe AtomicOp requests the device completes, e.g. ``FETCHADD_32 SWAP_32 CAS_32``; needs root on Linux
   * - ``pcie.atomic.requests``
     - —
     - Whether the device may send PCIe AtomicOp requests: ``Enabled`` or ``Disabled``; needs root on Linux
   * - ``pcie.tx.throughput``
     - MB/s
     - PCIe transmit throughput
   * - ``pcie.rx.throughput``
     - MB/s
     - PCIe receive throughput
   * - ``pcie.tx.throughput.kbs``
     - kB/s
     - PCIe transmit throughput (kB/s)
   * - ``pcie.rx.throughput.kbs``
     - kB/s
     - PCIe receive throughput (kB/s)
   * - ``pcie.replay.counter``
     - —
     - PCIe replay error counter
   * - ``ecc.mode.current``
     - —
     - ECC mode (enabled/disabled)
   * - ``ecc.errors.corrected.aggregate.total``
     - —
     - Total corrected ECC errors
   * - ``ecc.errors.uncorrected.aggregate.total``
     - —
     - Total uncorrected ECC errors
   * - ``ecc.errors.aggregate.total``
     - —
     - Total ECC errors (corrected + uncorrected)
   * - ``vf.enabled``
     - —
     - SR-IOV virtual functions enabled on the physical function
   * - ``ecc.mode.pending``
     - —
     - ECC state after the next reset: ``Enabled`` or ``Disabled``
   * - ``memory.offline_pages``
     - —
     - Device memory pages the driver has taken offline after errors (retired pages); ``N/A``
       where the driver has no page-offline support
   * - ``memory.repair_status``
     - —
     - Whether the device has had a repair performed, such as remapping faulty memory:
       ``Performed`` or ``Not Performed``; ``N/A`` where the driver does not track repairs
   * - ``ras.reset``
     - —
     - RAS reset error counter
   * - ``ras.programming.errors``
     - —
     - RAS programming error counter
   * - ``ras.driver.errors``
     - —
     - RAS driver error counter
   * - ``ras.cache.errors.correctable``
     - —
     - RAS correctable cache error counter
   * - ``ras.cache.errors.uncorrectable``
     - —
     - RAS uncorrectable cache error counter
   * - ``ras.non_compute.errors.correctable``
     - —
     - RAS correctable non-compute error counter
   * - ``ras.non_compute.errors.uncorrectable``
     - —
     - RAS uncorrectable non-compute error counter
   * - ``ras.non_compute.errors.total``
     - —
     - RAS non-compute error counter (correctable + uncorrectable)
   * - ``ras.memory.errors.correctable``
     - —
     - RAS correctable device memory error counter (xe netlink RAS category)
   * - ``ras.memory.errors.uncorrectable``
     - —
     - RAS uncorrectable device memory error counter (xe netlink RAS category)
   * - ``ras.pcie.errors.correctable``
     - —
     - RAS correctable PCIe subsystem error counter (xe netlink RAS category)
   * - ``ras.pcie.errors.uncorrectable``
     - —
     - RAS uncorrectable PCIe subsystem error counter (xe netlink RAS category)
   * - ``ras.soc_internal.errors.correctable``
     - —
     - RAS correctable SoC internal error counter (xe netlink RAS category)
   * - ``ras.soc_internal.errors.uncorrectable``
     - —
     - RAS uncorrectable SoC internal error counter (xe netlink RAS category)
   * - ``ras.compute.errors.correctable``
     - —
     - RAS correctable compute engine error counter (xe netlink RAS category)
   * - ``ras.compute.errors.uncorrectable``
     - —
     - RAS uncorrectable compute engine error counter (xe netlink RAS category)
   * - ``ras.fabric.errors.correctable``
     - —
     - RAS correctable fabric interconnect error counter (xe netlink RAS category)
   * - ``ras.fabric.errors.uncorrectable``
     - —
     - RAS uncorrectable fabric interconnect error counter (xe netlink RAS category)
   * - ``ras.scale.errors.correctable``
     - —
     - RAS correctable scale fabric error counter (xe netlink RAS category)
   * - ``ras.scale.errors.uncorrectable``
     - —
     - RAS uncorrectable scale fabric error counter (xe netlink RAS category)
   * - ``eu.active``
     - %
     - EU array active percentage (Intel Xe only)
   * - ``eu.stall``
     - %
     - EU array stall percentage (Intel Xe only)
   * - ``eu.idle``
     - %
     - EU array idle percentage (Intel Xe only)
   * - ``fan.speed``
     - %
     - Fan speed percentage
   * - ``addressing.mode``
     - —
     - Addressing mode: HMM when the device can access system allocator memory, None otherwise
   * - ``scheduler.mode``
     - —
     - Scheduler mode: timeout, timeslice or exclusive

The ``ecc.errors.*`` and ``ras.*`` error counters read the same RAS categories as ``stats -r``;
the ``ecc.errors.*`` totals add up every hardware category, i.e. all but resets, programming and
driver errors. A counter shows ``N/A`` when the device reports none of the categories it counts, as
opposed to ``0``, which means no errors were counted.
