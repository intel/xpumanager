vGPU
====

Create and remove virtual GPUs in SR-IOV (Single Root I/O Virtualization)
configuration. Allows partitioning a physical GPU into multiple virtual GPU
instances for use in virtualized environments.

.. note::

   This command is supported on Linux only.

.. note::

   Admin-only PF mode (the xe driver's ``admin_only_pf`` configfs setting) is not
   supported. In that mode the physical GPU is used only to administer its
   virtual GPUs and is not exposed to Level Zero on the host, so ``xpu-smi``
   cannot find the device and ``vgpu`` fails before it reaches the SR-IOV
   settings. Provision the virtual GPUs through the driver's sysfs
   ``sriov_admin`` interface instead.

Synopsis
--------

.. code-block:: text

   xpu-smi vgpu --precheck
   xpu-smi vgpu -d [deviceId] -c -n [vGpuNumber] [--lmem vGpuMemorySize]
   xpu-smi vgpu --device [deviceId] -c -n [vGpuNumber] [--lmem vGpuMemorySize]
   xpu-smi vgpu --device [pciBdfAddress] -c -n [vGpuNumber] [--lmem vGpuMemorySize]
   xpu-smi vgpu --device [deviceId] -r
   xpu-smi vgpu --device [pciBdfAddress] -r
   xpu-smi vgpu --device [deviceId] -l
   xpu-smi vgpu --device [pciBdfAddress] -l
   xpu-smi vgpu --device [deviceId] -s
   xpu-smi vgpu --device [pciBdfAddress] -s

Options
-------

.. option:: -h, --help

   Print this help message and exit.

.. option:: -j, --json

   Print result in JSON format.

.. option:: -d <deviceId>, --device <deviceId>, --id <deviceId>

   Device ID or PCI BDF address of the physical GPU to operate on. Accepts a
   comma-separated list to operate on several devices at once (e.g., ``-d 0,1``).

.. option:: --precheck

   Check whether BIOS settings are configured correctly and the system is ready
   to create virtual GPUs. Run this before attempting to create vGPUs.

.. option:: -c, --create

   Create virtual GPUs on the specified physical GPU. Requires ``-n``; ``--lmem`` is optional.
   On success, the memory each virtual GPU was actually given is printed.

.. option:: -n <count>, --number <count>

   The number of virtual GPUs to create, between 1 and the number the device supports.

.. option:: --lmem <MiB>[,<MiB>...]

   The local memory size (in MiB) to allocate to the virtual GPUs. Discrete GPUs only.

   Give one value to allocate the same size to every virtual GPU, or a
   comma-separated list with exactly one value per virtual GPU, in VF order,
   to size them individually. An ``M`` or ``MiB`` suffix is accepted.

   Every size must be a multiple of 2 MiB; sizes are not rounded. The total
   must fit in the device memory the driver can provision to virtual GPUs:
   the free device memory less the amount it keeps back for the physical GPU.

   If ``--lmem`` is omitted, the driver gives each virtual GPU its default size.

   Memory still reserved for virtual GPUs beyond ``-n`` (for example, by an earlier
   attempt) is released before the sizes are checked. If creation fails at any
   step, every setting already changed, including those reservations, is restored.

   Examples: ``--lmem 500``, ``--lmem 8192,4096,4096``

.. option:: -r, --remove

   Remove all virtual GPUs on the specified physical GPU.

.. option:: -l, --list

   List all virtual GPUs on the specified physical GPU.

.. option:: -s, --stats

   Show statistics data for all virtual GPUs on the specified physical GPU.

Examples
--------

Check system readiness for vGPU creation:

.. code-block:: shell

   xpu-smi vgpu --precheck

Create 4 virtual GPUs on device 0, each with 500 MiB of local memory:

.. code-block:: shell

   xpu-smi vgpu --device 0 -c -n 4 --lmem 500

Create 3 virtual GPUs on device 0 with 8 GiB, 4 GiB and 4 GiB of memory:

.. code-block:: shell

   xpu-smi vgpu --device 0 -c -n 3 --lmem 8192,4096,4096

List all virtual GPUs on device 0:

.. code-block:: shell

   xpu-smi vgpu --device 0 -l

Show statistics for all virtual GPUs on device 0:

.. code-block:: shell

   xpu-smi vgpu --device 0 -s

Remove all virtual GPUs from device 0:

.. code-block:: shell

   xpu-smi vgpu --device 0 -r
