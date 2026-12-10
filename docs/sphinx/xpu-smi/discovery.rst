Discovery
=========

Discover the GPU devices installed on this machine and provide device information.

Synopsis
--------

.. code-block:: text

   xpu-smi discovery
   xpu-smi discovery -d [deviceId]
   xpu-smi discovery --device [deviceId]
   xpu-smi discovery --device [pciBdfAddress]
   xpu-smi discovery --device [deviceId] -j
   xpu-smi discovery --dump [propertyIds]

Options
-------

.. option:: -h, --help

   Print this help message and exit.

.. option:: -j, --json

   Print result in JSON format.

.. option:: -d <deviceId>, --device <deviceId>, --id <deviceId>

   Device ID or PCI BDF address to query. When specified, displays more detailed
   information about the given device. Accepts a comma-separated list to query
   several devices at once (e.g., ``-d 0,1,4`` or ``-d 0,0000:4d:00.0``).

.. option:: --pf, --physicalFunction

   Display the physical functions only.

.. option:: --vf, --virtualFunction

   Display the virtual functions only.

.. option:: --dump <propertyIds>

   Dump one or more device properties in CSV format. Accepts a comma-separated list
   of property IDs. Use ``-1`` to dump all properties.

   .. list-table:: Property IDs
      :widths: 10 90
      :header-rows: 1

      * - ID
        - Property
      * - 1
        - Device ID
      * - 2
        - Device Name
      * - 3
        - Vendor Name
      * - 4
        - SOC UUID
      * - 5
        - Serial Number
      * - 6
        - Core Clock Rate
      * - 7
        - Stepping
      * - 8
        - UMD Version
      * - 9
        - GFX Firmware Version
      * - 10
        - GFX Data Firmware Version
      * - 11
        - PCI BDF Address
      * - 12
        - PCI Slot
      * - 13
        - PCIe Generation
      * - 14
        - PCIe Max Link Width
      * - 15
        - OAM Socket ID
      * - 16
        - Memory Physical Size
      * - 17
        - Number of Memory Channels
      * - 18
        - Memory Bus Width
      * - 19
        - Number of EUs
      * - 20
        - Number of Media Engines
      * - 21
        - Number of Media Enhancement Engines
      * - 22
        - GFX Firmware Status
      * - 23
        - PCI Vendor ID
      * - 24
        - PCI Device ID
      * - 25
        - Number of Tiles
      * - 26
        - Number of Slices
      * - 27
        - Number of Sub-slices per Slice
      * - 28
        - Number of EUs per Sub-slice
      * - 29
        - Number of Threads per EU
      * - 30
        - Physical EU SIMD Width
      * - 31
        - Max Command Queue Priority
      * - 32
        - Max Hardware Contexts
      * - 33
        - Memory Free Size
      * - 34
        - Memory ECC State
      * - 35
        - Kernel Version
      * - 36
        - DRM Device (Linux only)
      * - 37
        - Device Type
      * - 38
        - SKU Type
      * - 39
        - PCIe Max Bandwidth
      * - 40
        - AMC Firmware Name
      * - 41
        - AMC Firmware Version
      * - 42
        - OPROM Code Firmware Name
      * - 43
        - OPROM Code Firmware Version
      * - 44
        - OPROM Data Firmware Name
      * - 45
        - OPROM Data Firmware Version
      * - 46
        - Part Number
      * - 47
        - Memory Type
      * - 48
        - Memory Vendor
      * - 49
        - KMD Version
      * - 50
        - Thermal Design Power
      * - 51
        - AMC Firmware SVN State

.. option:: --listamcversions

   Show all AMC firmware versions.

Device Properties
-----------------

``xpu-smi discovery --device <deviceId>`` prints the properties of a single device,
grouped and ordered as follows:

.. list-table::
   :widths: 30 70
   :header-rows: 1

   * - Group
     - Properties (in display order)
   * - Basic Device Information
     - Device Type, Device Name, Device State, Recovery Action, PCI Vendor ID,
       PCI Device ID, Vendor Name, SOC UUID, Serial Number, Part Number, Core Clock Rate,
       Thermal Design Power, Stepping, SKU Type
   * - Driver and Firmware
     - UMD Version, KMD Version, Kernel Version, GFX Firmware Name,
       GFX Firmware Version, GFX Firmware Status, GFX Data Firmware Name,
       GFX Data Firmware Version, OPROM Code Firmware Name,
       OPROM Code Firmware Version, OPROM Data Firmware Name,
       OPROM Data Firmware Version (each OPROM image only when the device
       supports it)
   * - PCIe Information
     - PCI BDF Address, DRM Device (Linux only), PCI Slot, OAM Socket ID, PCIe Generation,
       PCIe Max Link Width, PCIe Max Bandwidth
   * - Memory Information
     - Memory Type, Memory Physical Size, Memory Physical Size (Bytes),
       Memory Free Size (Bytes), Memory Vendor,
       ECC State, Number of Memory Channels, Memory Bus Width,
       Max Hardware Contexts, Max Command Queue Priority
   * - EU and Architecture Information
     - Number of EUs, Number of Tiles, Number of Slices,
       Number of Sub Slices per Slice, Number of EUs per Sub Slice,
       Number of Threads per EU,
       Physical EU SIMD Width, Number of Media Engines,
       Number of Media Enhancement Engines
   * - AMC Firmware Information
     - AMC Firmware Name, AMC Firmware Version, AMC Firmware SVN State

Properties that the platform does not report are shown as ``N/A``, ``unknown``, or
are omitted.

**AMC Firmware SVN State** (JSON key ``amc_firmware_svn_state``) tells whether
the AMC's security revision number (SVN), the lowest security revision of
firmware it accepts, is at the level of the firmware it runs:

* ``Pending``: the AMC reports a component whose SVN is not yet at that level,
  so the AMC still accepts older firmware for it. Commit it with
  ``xpu-smi updatefw -d <deviceId> -t AMC --set-svn``.
* ``Up to date``: nothing is pending.
* ``Not supported``: the AMC does not support SVN update requests.
* ``Unknown``: the AMC's firmware parameters could not be read in full, so a
  pending SVN cannot be ruled out.

It is read from the AMC each time, from the same GetFirmwareParameters response as
the AMC firmware version, and only by ``--device`` and ``--dump``, not by the
device list.

.. note::

   **UMD Version** and **KMD Version** name different components. UMD Version is
   the Level Zero user-mode driver release, reported as ``Major.Minor.Build``
   (e.g. ``1.3.36012``). KMD Version identifies the kernel-mode driver (``xe`` or
   ``i915``, whichever is bound to that GPU) by its release version, the
   ``version`` field of ``modinfo xe``. Both are also shown in the ``xpu-smi``
   dashboard banner.

   Only the out-of-tree driver installed via DKMS declares a release version, and
   it names the driver package outright — for example
   ``xeb_v7.1.4.31_260728.26``, extracted from the full
   ``backported from (365b81808) using backports xeb_v7.1.4.31_260728.26 for
   7.0.0-14-generic Kernel`` string that ``/sys/module/xe/version`` holds.

   The in-tree driver declares none, but it ships with the kernel, so the
   kernel's version identifies it and is reported instead, marked as in-tree —
   for example ``6.8.0-45 (in-tree)`` for kernel ``6.8.0-45-generic``. The
   distro build number (``-45``) is kept because distributions backport driver
   code without changing the base version: Ubuntu ``6.8.0-45`` and ``6.8.0-90``
   carry different driver code, and RHEL 9 ``5.14.0-503.40.1.el9_5.x86_64``,
   reported as ``5.14.0-503.40.1 (in-tree)``, carries a driver backported from
   6.x. The full release is shown under Kernel Version. On a host that mixes
   both drivers, the dashboard banner shows the out-of-tree release.

   Windows exposes no KMD version. KMD Version is then omitted from the text
   output, the JSON key ``kernel_driver_version`` is left out, and the dashboard
   banner drops the field. ``--dump 49`` asks for the column explicitly, so it
   is spelled ``N/A`` there instead of disappearing.

   **GFX Firmware Version** and **GFX Data Firmware Version** come from Level Zero
   sysman, which reads them through the IGSC library it loads (``libigsc`` on
   Linux, ``igsc.dll`` on Windows). When sysman cannot read them, both are left
   empty and **GFX Firmware Status** reads ``unknown``. If ``xpu-smi`` can still
   query the GFX firmware itself over the device's MEI node (on Linux this needs
   root), showing the status also prints an error that names the device and the
   node. Sysman's IGSC library is then missing or fails to load, or, on Linux,
   ``libigsc`` is older than 1.1.0, the first release that finds a firmware
   interface exposed as a separate PCI function.

   **Memory Type** is resolved from two Level Zero sources, because neither is
   complete on its own: the sysman memory type is per memory module and is the
   only source that names a product-specific type such as ``LPDDR5X``, while the
   core device memory extension type distinguishes memory generations the sysman
   enumeration cannot express (it has a single ``HBM`` value, where the core type
   separates HBM2/HBM2E/HBM3/HBM3E/HBM4). Whichever source names the memory more
   specifically is reported, so the property is populated on platforms whose
   sysman layer reports no type at all. It reads ``unknown`` when neither source
   names a type.

   **Memory Vendor** is read from the Level Zero sysman memory vendor
   extension and is shown with its vendor ID, for example ``Hynix (0x8600)``.
   It reads ``N/A`` when the driver does not expose the vendor.

Examples
--------

List all GPUs:

.. code-block:: shell

   xpu-smi discovery

Show detailed info for device 0:

.. code-block:: shell

   xpu-smi discovery --device 0

Show detailed info in JSON format:

.. code-block:: shell

   xpu-smi discovery --device 0 -j

With more than one device, for example ``--device 0,1``, the JSON output is a single object whose
``device_list`` holds one entry per device, in the same shape as ``xpu-smi discovery -j``.

Dump device name and PCI BDF for all devices in CSV format:

.. code-block:: shell

   xpu-smi discovery --dump 2,11

Dump all properties in CSV format:

.. code-block:: shell

   xpu-smi discovery --dump -1

List all AMC firmware versions:

.. code-block:: shell

   xpu-smi discovery --listamcversions
