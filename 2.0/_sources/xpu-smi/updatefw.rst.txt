UpdateFW
========

Update GPU firmware. Supports direct GPU firmware types (GFX, GFX_DATA, FDO,
OP_CODE, OP_DATA) as well as AMC (Add-in card Management Controller) firmware
on supported server platforms. COMPOSITE takes a single PLDM firmware update
package and applies every component in it that the target accepts.

A component the device has no firmware endpoint for is skipped without failing
the update, as one package covers a family of boards. A component that does
have an endpoint and fails to flash stops the remaining components on that
device; other devices continue.

Synopsis
--------

.. code-block:: text

   xpu-smi updatefw -d [deviceId] -t GFX -f [imageFilePath]
   xpu-smi updatefw --device [deviceId] -t GFX -f [imageFilePath]
   xpu-smi updatefw --device [pciBdfAddress] -t GFX -f [imageFilePath]
   xpu-smi updatefw --device [deviceId] -t FDO -f [imageFilePath]
   xpu-smi updatefw --device [deviceId] -t COMPOSITE -f [packageFilePath]
   xpu-smi updatefw --device [deviceId] -t COMPOSITE -f [packageFilePath] --fdo
   xpu-smi updatefw -t AMC -f [imageFilePath]
   xpu-smi updatefw --device [deviceId] -t AMC --set-svn

Options
-------

.. option:: -h, --help

   Print this help message and exit.

.. option:: -j, --json

   Print result in JSON format.

.. option:: -d <deviceId>, --device <deviceId>, --id <deviceId>

   The device ID or PCI BDF address to update. Accepts a comma-separated list to
   update several devices at once (e.g., ``-d 0,1,4``). If not specified, the
   firmware image is applied to all compatible devices. This includes devices
   in survivability mode that can take the update: Level Zero Sysman offers only
   part of their firmware, in flash override mode only the FDO image, and
   ``OP_CODE`` and ``OP_DATA`` are not supported on them. A device in
   survivability mode that cannot take the update is skipped, with a message
   that says why.

.. option:: -t <type>, --type <type>

   The firmware type to update. Valid values:

   .. list-table::
      :widths: 20 80
      :header-rows: 1

      * - Type
        - Description
      * - ``GFX``
        - Graphics firmware
      * - ``GFX_DATA``
        - Graphics data firmware
      * - ``FDO``
        - Field-deployable firmware
      * - ``AMC``
        - Add-in card Management Controller firmware
      * - ``OP_CODE``
        - Option ROM code
      * - ``OP_DATA``
        - Option ROM data
      * - ``COMPOSITE``
        - PLDM (DSP0267 Type 5) firmware update package holding several components

   .. note::

      Before a ``GFX_DATA`` image is flashed, its version is compared with the
      GFX data firmware installed on the device, by the version rules of the IGSC
      library, and an image the device would refuse is not flashed. The main
      rule concerns the OEM manufacturing data version: an image in version
      format 1 must have a higher one than the installed firmware, and an image
      in format 2 a different one, so the installed ``GFX_DATA`` version cannot
      be flashed again. If the device records an unfinished ``GFX_DATA``
      update, the image is compared with that update instead. The error message
      names the version that blocked the update; ``xpu-smi discovery`` shows the
      installed one as *GFX Data Firmware Version*. If either version cannot be
      read, the image is flashed and the device decides. ``--force`` does not
      override these rules.

   .. note::

      ``GFX``, ``GFX_DATA``, ``OP_CODE`` and ``OP_DATA`` images are flashed
      through Level Zero Sysman, which reaches the firmware through the shared
      ``igsc`` library (igsc 1.1.0 or newer). Without a usable ``igsc``, Sysman
      exposes none of this firmware and ``xpu-smi discovery`` shows an empty
      *GFX Firmware Version*. An update of one of these types then stops before
      anything is flashed, with an error that names the type and the device,
      for example ``Level Zero Sysman exposes no GFX firmware on device 0.``,
      followed by a reminder to install ``igsc``. A ``COMPOSITE`` update skips
      the package's ``GFX_CODE`` and ``GFX_DATA`` components on such a device;
      run it with ``XPU_SMI_LOG_LEVEL=DBG`` to see why each one was skipped.

.. option:: -f <path>, --file <path>

   Path to the firmware image file on the local filesystem. With
   ``-t COMPOSITE`` this is a PLDM firmware update package rather than a single
   image.

.. option:: -y, --assumeyes

   Assume yes to all confirmation prompts (non-interactive mode).

.. option:: --force

   Force the GFX firmware update even if the existing firmware is up to date.
   This option applies to GFX firmware only.

.. option:: --fdo

   Only valid with ``-t COMPOSITE``. Flash the ``IFWI`` component of the package
   to the flash override device and nothing else. Without this option ``IFWI``
   is left out, because it is a device recovery image.

.. option:: --set-svn

   Only valid with ``-t AMC`` and without ``--file``. Commit the security
   revision number (SVN) of the AMC firmware that runs now: send the PLDM
   UpdateSecurityRevision command for every AMC component whose SVN is pending,
   as ``xpu-smi discovery --device`` shows under **AMC Firmware SVN State**. An
   AMC with nothing pending is left as it is. Committing the SVN cannot be
   undone: firmware with a lower SVN can no longer be installed, even with
   ``--force``.

   New AMC firmware becomes active only after a system reset, so commit its SVN
   after that reset. While new firmware still waits for activation, nothing is
   committed and the command fails, as it would commit the SVN of the old
   firmware. ``--set-svn`` cannot be combined with ``--force``. Without ``-y``
   the command asks for confirmation.

AMC Security Revision Number
----------------------------

The AMC keeps a security revision number (SVN): it refuses firmware whose SVN is
lower, even with ``--force``, so that older firmware with known security issues
cannot be installed again. An AMC firmware update asks the AMC to delay its SVN
update (the Security Revision Number Delayed Update option of DMTF DSP0267), so
the previous firmware can still be installed if the new one has to be rolled
back. ``xpu-smi discovery --device`` shows the state under **AMC Firmware SVN
State**.

The delay is requested only for a component that the AMC reports support for
(the DSP0267 capability bits) and whose image in the package supports it (bit 3
of its ComponentOptions). The firmware the AMC runs during the update is the one
that decides, so an update from AMC firmware without SVN control cannot delay
the SVN of the new firmware. When the AMC reports SVN control but its firmware
parameters cannot be read in full, the delay is requested for every component
whose image supports it.

The SVN of new AMC firmware is committed in three steps:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t AMC -f /path/to/amc_firmware.bin
   # reset the system, which activates the new AMC firmware
   xpu-smi updatefw --device 0 -t AMC --set-svn

Examples
--------

Update GFX firmware on device 0:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t GFX -f /path/to/gfx_firmware.bin

Update GFX firmware on device addressed by PCI BDF:

.. code-block:: shell

   xpu-smi updatefw --device 0000:4d:00.0 -t GFX -f /path/to/gfx_firmware.bin

Update FDO firmware on device 0 without confirmation:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t FDO -f /path/to/fdo_firmware.bin -y

Update AMC firmware on all compatible devices:

.. code-block:: shell

   xpu-smi updatefw -t AMC -f /path/to/amc_firmware.bin

Commit the security revision number of the AMC firmware device 0 runs, after the
system reset that activated it:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t AMC --set-svn

Force GFX firmware update even if up to date:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t GFX -f /path/to/gfx_firmware.bin --force

Apply every applicable component of a composite package to device 0:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t COMPOSITE -f /path/to/package.bin

Recover device 0 by flashing only the IFWI component of a composite package:

.. code-block:: shell

   xpu-smi updatefw --device 0 -t COMPOSITE -f /path/to/package.bin --fdo

Obtaining Firmware Binaries for Arc Pro (Battlemage) GPUs
---------------------------------------------------------

Firmware images for Intel(R) Arc Pro Series (Battlemage / BMG) GPUs are
distributed through the Linux Vendor Firmware Service (LVFS). To gather the
binaries required by the ``updatefw`` command:

#. Browse the LVFS catalog and search for your device at
   `LVFS Arc Battlemage search <https://fwupd.org/lvfs/search?value=Arc+Battlemage>`_,
   then navigate to the exact Arc Pro GPU SKU you want to update.

#. On that device's page, click **Download archive** to download the cabinet
   (``.cab``) file for that BMG GPU.

#. Use the ``cabextract`` tool to extract the contents of the ``.cab`` archive.
   It contains multiple firmware files — typically ``fwcode``, ``fwdata``,
   ``opromcode``, and ``opromdata`` for your specific device. Choose the file
   matching the firmware type you want to update.

   .. code-block:: shell

      cabextract firmware-archive.cab

#. Confirm the type is supported by ``xpu-smi`` — run ``xpu-smi updatefw --help``
   to list the supported firmware types (see the ``-t`` option above for the
   mapping). If the type is supported, feed the extracted file to the update
   command:

   .. code-block:: shell

      xpu-smi updatefw --device 0 -t GFX -f /path/to/fwcode

.. note::

   The file names inside the cabinet map to the ``updatefw`` firmware types
   (for example, ``fwcode`` / ``fwdata`` correspond to the GFX code and data
   images). Only the types listed under the ``-t`` option can be flashed with
   ``xpu-smi``.
