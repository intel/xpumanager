PS
==

List status of processes currently using GPU resources.

.. note::

   This command is supported on Linux only.

Synopsis
--------

.. code-block:: text

   xpu-smi ps
   xpu-smi ps -d [deviceId]
   xpu-smi ps --device [deviceId]
   xpu-smi ps --device [deviceId] -j
   xpu-smi ps --timestamp
   xpu-smi ps --timestamp -j
   xpu-smi ps --metrics [mem,engines,eu]

Output Columns
--------------

.. list-table::
   :widths: 15 85
   :header-rows: 1

   * - Column
     - Description
   * - PID
     - Process ID
   * - Command
     - Process command name
   * - Type
     - Engine type used by the process: ``Compute``, ``Graphic``, ``Media``, ``Copy``, ``Mixed``, or ``-`` when unknown
   * - DeviceID
     - Device ID the process is using
   * - SHR
     - Size of shared device memory mapped into the process, in kB (may not be available on all platforms)
   * - MEM
     - Device memory allocated by this process, in kB (may not be available on all platforms)
   * - Cmp%
     - Compute engine utilisation percentage (200 ms measurement window via ``/proc`` fdinfo)
   * - Rnd%
     - Render engine utilisation percentage
   * - EncDec%
     - Video encode and decode utilisation percentage; xe reports both on one engine, so they are not shown apart. ``video_pct`` in JSON
   * - VPP%
     - Video post-processing utilisation percentage: scaling, color conversion and similar, on the video enhancement engine. ``video_enhancement_pct`` in JSON
   * - Cpy%
     - Copy engine utilisation percentage
   * - EUAct%
     - EU shader execution percentage, proportionally attributed per process (requires ``CAP_PERFMON`` or root; shown only when data is available)
   * - EUStl%
     - EU shader stall percentage, proportionally attributed per process (requires ``CAP_PERFMON`` or root; shown only when data is available)

Options
-------

.. option:: -h, --help

   Print this help message and exit.

.. option:: -j, --json

   Print result in JSON format.

.. option:: -d <deviceId>, --device <deviceId>, --id <deviceId>

   The device ID or PCI BDF address. Accepts a comma-separated list to list
   processes from several devices at once (e.g., ``-d 0,1,4``). If not
   specified, processes from all GPUs are listed.

.. option:: --timestamp

   Prepend an ISO-8601 UTC timestamp to the output.  In text mode a
   timestamp line is printed before the process table; in JSON mode a
   ``"timestamp"`` field is added as the first key in the output object.

   The timestamp is captured at the start of the 200 ms fdinfo measurement
   window, so it represents the beginning of the sample interval rather than
   the time the output is printed.

   Useful when invoking ``ps`` repeatedly from a shell loop to distinguish
   successive samples in captured output, for example
   ``while true; do xpu-smi ps --timestamp; sleep 1; done``.

.. option:: --metrics <groups>

   Show only these column groups, comma-separated (default: all):

   - ``mem``: SHR and MEM
   - ``engines``: the per-engine utilisation columns
   - ``eu``: EUAct% and EUStl%

   PID, Command, Type and DeviceID are always shown. In JSON the fields of the
   groups left out are omitted. Without ``eu`` the EU metrics are not sampled,
   and Sysman alone lists the processes, without loading the compute runtime.

Examples
--------

List all processes using any GPU:

.. code-block:: shell

   xpu-smi ps

List processes using device 0:

.. code-block:: shell

   xpu-smi ps --device 0

List processes using device 0 in JSON format:

.. code-block:: shell

   xpu-smi ps --device 0 -j

List processes with a UTC timestamp prefix:

.. code-block:: shell

   xpu-smi ps --timestamp

Sample output with ``--timestamp``:

.. code-block:: text

   2026-09-10T14:32:01.123Z
   PID      Command            Type       DeviceID       SHR (KiB)      MEM (KiB)      Cmp%   Rnd%   Med%   Cpy%
   1234     compute_app        Compute    0              0              512000         87.3   0.0    0.0    0.0

JSON output with ``"timestamp"`` as the leading key:

.. code-block:: shell

   xpu-smi ps --timestamp -j

.. code-block:: json

   {
     "timestamp": "2026-09-10T14:32:01.123Z",
     "device_util_by_proc_list": [...]
   }
