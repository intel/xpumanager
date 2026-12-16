Stats
=====

List GPU device statistics. Displays a snapshot of current performance metrics
including utilization, power, frequency, temperature, memory, and error counters.

Synopsis
--------

.. code-block:: text

   xpu-smi stats
   xpu-smi stats -d [deviceId]
   xpu-smi stats --device [deviceId]
   xpu-smi stats --device [pciBdfAddress]
   xpu-smi stats --device [deviceId] -j
   xpu-smi stats --device [deviceId] -e
   xpu-smi stats --device [deviceId] -e -j
   xpu-smi stats --device [deviceId] -r
   xpu-smi stats --device [deviceId] -r -j
   xpu-smi stats --device [deviceId] --samples [count] --interval [milliseconds]
   xpu-smi stats --device [deviceId] --list-offline-pages

Options
-------

.. option:: -h, --help

   Print this help message and exit.

.. option:: -j, --json

   Print result in JSON format.

.. option:: -d <deviceId>, --device <deviceId>, --id <deviceId>

   The device ID or PCI BDF address to query. Accepts a comma-separated list to
   query several devices at once (e.g., ``-d 0,1,4``). If omitted, statistics
   for all detected devices are displayed.

.. option:: -e, --eu

   Show EU (Execution Unit) array metrics: Active, Stall, and Idle percentages.

.. option:: -r, --ras

   Show RAS (Reliability, Availability, Serviceability) error metrics, including
   correctable and uncorrectable error counters per category.

.. option:: --list-offline-pages

   List offline memory pages. This option is exclusive — no other stats are
   shown when it is used.

   Requires offline-page reporting support from the GPU, its kernel driver and
   Level Zero. Where it is unavailable the command reports ``Offline memory page
   reporting is not supported on this device or driver`` once, with the Level
   Zero status code, and exits non-zero; with ``-j`` each
   device object carries ``"supported": false`` together with ``error`` and
   ``error_code`` fields.

.. option:: --samples <count>

   Number of samples to collect before computing the displayed statistics.
   Default: ``2``. At least two sampling rounds are always taken, so
   ``--samples 1`` also takes two; the ``Samples`` row shows the number taken.

.. option:: --interval <milliseconds>

   Sampling interval in milliseconds between samples. Default: ``100``.

Output Metrics
--------------

The following metrics are reported per device and per tile where applicable:

.. list-table::
   :widths: 40 60
   :header-rows: 1

   * - Metric
     - Notes
   * - Samples
     - Device level; the number of sampling rounds taken and the ``--interval``
       pause before each, e.g. ``2 (100 ms interval)``. In JSON:
       ``sampling.samples`` and ``sampling.interval_ms``
   * - GPU Utilization (%)
     - Busiest engine on the tile; device average for multi-tile
   * - Compute / Render / Media / Copy Engine Utilization (%)
     - Per tile; averaged over the engines of that class
   * - EU Array Active / Stall / Idle (%)
     - Per tile; shown with ``-e``
   * - GPU Power (W)
     - Per tile and device
   * - GPU Frequency (MHz)
     - Per tile and device
   * - GPU Frequency Range (MHz)
     - Per tile; the range the driver requests GPU clocks within, as
       ``min - max``: the range ``config --frequencyrange`` sets, or the driver
       default. It is read, not sampled. In JSON:
       ``frequency.gpu_frequency_range_mhz.tile_<id>`` with ``min`` and ``max``.
       A tile without a usable range has no line; ``N/A`` when no tile has one
   * - Media Frequency (MHz)
     - Per tile and device
   * - GPU Core Temperature (°C)
     - Per tile
   * - GPU Memory Temperature (°C)
     - Per tile
   * - GPU VR Temperature (°C)
     - Per tile (voltage regulator)
   * - Fan Speed (%)
     - Per fan
   * - GPU Memory Read / Write (kB/s)
     - Per tile
   * - GPU Memory Bandwidth (%)
     - Per tile. Reported as 0 when the driver does not provide peak memory bandwidth; this is a placeholder, not a measurement.
   * - GPU Memory Used (MiB)
     - Per tile
   * - PCIe Read / Write (kB/s)
     - Device level
   * - Fabric RX / TX (kB/s)
     - Device level; shown when fabric ports present
   * - RAS Error Counters
     - Per category (Reset, Programming, Driver, Cache, Mem); shown with ``-r``
   * - [domain] Energy Consumed (J)
     - Device level; energy consumed over the measurement window, summed from the per-tile
       counters (a delta, not the cumulative counter that ``xpu-smi dump`` reports as
       ``energy.consumed``). The label is prefixed with the power domain the reading came from,
       e.g. ``Card Energy Consumed (J)``; it is left unprefixed when the contributing tiles do
       not share one domain. ``N/A`` when the device exposes no readable subdevice-, card-,
       package- or GPU-level power domain
   * - Offline Memory Pages
     - Count; shown with ``--list-offline-pages``

Reading the Statistics
----------------------

Most per-tile metrics are shown as ``avg``, ``min``, ``max`` and ``current``:
the average, lowest and highest of the values measured during this run, and the
last one. Most metrics, such as power, clock and temperature, give one value
per sampling round. Memory and PCIe throughput are measured between
consecutive rounds, so they have one value fewer, and some values are measured
once over the whole run. They describe this run only, not a limit of the
device. With the default of two rounds 100 ms apart, a value that holds steady,
such as the clock of an idle or fully loaded GPU, shows the same number four
times, and so do memory and PCIe throughput; use ``--samples`` and
``--interval`` to measure over a longer window.

In particular, the ``min`` and ``max`` of ``GPU Frequency (MHz)`` are the
lowest and highest clock seen, not the frequency range. The range set with
``xpu-smi config --frequencyrange``, or the driver default, is shown in the
``GPU Frequency Range (MHz)`` row below it. The driver requests clocks within
that range, but the clock can be lower: 0 MHz when the GPU is idle and powered
down, or less when it is held back by power or thermal limits.

Examples
--------

Show stats for all GPUs:

.. code-block:: shell

   xpu-smi stats

Show stats for device 0:

.. code-block:: shell

   xpu-smi stats --device 0

Show stats including EU metrics in JSON format:

.. code-block:: shell

   xpu-smi stats --device 0 -e -j

Show RAS error counters for device 0:

.. code-block:: shell

   xpu-smi stats --device 0 -r

List offline memory pages:

.. code-block:: shell

   xpu-smi stats --device 0 --list-offline-pages

Collect 10 samples at 200ms intervals:

.. code-block:: shell

   xpu-smi stats --device 0 --samples 10 --interval 200
