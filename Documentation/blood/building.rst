.. SPDX-License-Identifier: GPL-2.0-only

=======================
Building Blood policies
=======================

Requirements
============

Use an x86-64 kernel build with Clang, the LLVM integrated assembler and
LLD.  See :doc:`../kbuild/llvm` for the kernel toolchain conventions.
Use Python 3 and a matching LLVM tool set.  The adapter looks beside
``clang`` or ``clang-N`` for ``llvm-link``, ``opt``, ``llvm-extract``,
``llc``, ``llvm-nm``, ``llvm-readobj`` and ``llvm-objdump``, with the same
numeric suffix as Clang.  Its checks depend on LLVM's IR, disassembly and
object report formats.  LLVM 23.1.7 is a reference toolchain.

Set ``BLOODC`` to the absolute path of the official Blood 0.0.23 executable.
The adapter checks its version output for ``0.0.23``, ``304e45c1`` and
``ce5d0f30``.  The compiler must work offline with automatic toolchain
selection disabled.  Enabling ``CONFIG_BLOOD`` alone does not run it.

``CONFIG_BLOOD`` requires ``X86_64``, ``CC_IS_CLANG``, ``AS_IS_LLVM`` and
``LD_IS_LLD``.  Kconfig excludes ``LTO``, ``CFI``, ``X86_KERNEL_IBT``,
``CALL_PADDING``, ``MITIGATION_RETHUNK``, ``MITIGATION_SLS``, ``KASAN``,
``KMSAN``, ``KCSAN``, ``UBSAN`` and ``KCOV``.  The adapter checks the
resolved configuration again.  The separate code generator cannot provide
the guarantees these options require.

.. warning::

   Use a fresh output directory for an isolated synthetic test kernel.
   Leave existing kernel configurations and their protections intact.
   The following minimal configuration is for building test objects.

Build the examples
==================

From the source root, choose a new absolute output path and keep the same
toolchain and output directory throughout.  For example::

   out=/absolute/path/to/new-test-output
   blood=/absolute/path/to/blood
   kbuild()
   {
       make O="$out" ARCH=x86_64 LLVM=1 BLOODC="$blood" "$@"
   }
   kbuild allnoconfig
   scripts/config --file "$out/.config" -e MODULES -e SAMPLES -e BLOOD \
       -m SAMPLE_BLOOD_MINIMAL
   kbuild olddefconfig
   grep -E '^CONFIG_(BLOOD|SAMPLES|SAMPLE_BLOOD_MINIMAL)=' "$out/.config"
   kbuild samples/blood/minimal/

Check for ``BLOOD=y``, ``SAMPLES=y`` and ``SAMPLE_BLOOD_MINIMAL=m``.
Kconfig can drop a requested option when a prerequisite is missing.
The directory target builds the selected objects.  For a complete kernel
and module build use ``kbuild all``.  The minimal module calls
``blood_hysteresis(active, level)``: levels at or below 30 clear the state,
levels at or above 70 set it and intermediate levels preserve its truth
value.

Add the built-in tests and the simulated I2C driver incrementally::

   scripts/config --file "$out/.config" -e KUNIT -e I2C -e HWMON -e SYSFS \
       -e SAMPLE_BLOOD_I2C_HWMON -e SAMPLE_BLOOD_KUNIT_TEST \
       -e SAMPLE_BLOOD_I2C_HWMON_KUNIT_TEST
   kbuild olddefconfig
   grep -E '^CONFIG_(BLOOD|KUNIT|I2C|HWMON|SYSFS|SAMPLE_BLOOD_.*)=' \
       "$out/.config"
   kbuild samples/blood/
   kbuild vmlinux

Both tests require ``KUNIT=y``.  The I2C suite also requires the driver
built in.  Check that the requested options above resolve to ``y``.
Building the objects does not run KUnit.  For execution use an isolated
x86-64 test guest with its own boot and console settings, preserving the
Blood prerequisites.  See :doc:`../dev-tools/kunit/index`.

The minimal sample is module-only.  The I2C driver above and these other
drivers under ``SAMPLES`` are tristates.  These samples and their tests
default to off.  Check the dependencies in ``samples/blood/Kconfig``:

* ``SAMPLE_BLOOD_SPI_GPIO`` requires ``SPI``, ``GPIOLIB``, ``HWMON`` and
  ``SYSFS``.  Its built-in test adds the :ref:`blood-spi-pair` fixture.
* ``SAMPLE_BLOOD_USB_METER`` requires ``USB`` and ``SYSFS``.
* ``SAMPLE_BLOOD_PLATFORM_WORK`` requires ``COMMON_CLK`` and
  ``RESET_CONTROLLER``.

The corresponding ``SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST``,
``SAMPLE_BLOOD_USB_METER_KUNIT_TEST`` and
``SAMPLE_BLOOD_PLATFORM_WORK_KUNIT_TEST`` options require ``KUNIT=y``
and the respective driver built in.  The SPI and platform work tests
also require ``DEBUG_TEST_DRIVER_REMOVE=n`` and ``DEBUG_KOBJECT_RELEASE=n``.

Selecting a sample only enables its build rule.  Each policy must pass the
adapter's instruction checks for the selected toolchain.

How Kbuild builds a policy
==========================

For the standard scalar path, the sample Makefile includes
``scripts/Makefile.blood`` after setting ``blood-object``, ``blood-entry``
and ``blood-symbol``.  Setting
``blood-kernel-api := y`` adds the local ``bk`` package and selects the
64-bit interface in :doc:`bindings`.  The independent minimal package
specifies ``toolchain: "0.0.23"`` in its manifest and uses a
``u32 (u32, u32)`` entry.

``scripts/blood/compile.py`` performs these steps:

1. Check ``include/config/auto.conf``, the entry and symbol names and the
   compiler paths.  Copy regular, flat ``*.blood`` sources into a temporary
   directory beside the output object.  The adapter checks the manifest
   fields and rejects symlinked sources and supplied workspace files.
   For the kernel API it writes a two-member workspace with ``kernel`` and
   ``driver`` and pins the toolchain there.  The cache is outside the
   staged source directory.
2. Run ``blood check`` and emit LLVM IR for ``x86_64-unknown-linux-gnu``.
   Check the data layout and supply the common layout to a recognized
   layout-less diagnostic string table.  Link the IR, internalize other
   symbols, optimize, remove dead code, lower switches, name instructions
   and extract the entry recursively.
3. Check for a single hidden, non-unwinding integer function with the red
   zone disabled.  The allowed IR covers scalar tests, branches, integer
   conversions, bit operations and limited arithmetic.  Calls, global
   state, loads, stores and stack allocation are outside this interface.
   Reject cyclic or unreachable blocks, order the blocks for forward
   control flow and run the LLVM verifier again.
4. Lower with the static kernel code model and floating-point and vector
   facilities disabled.  Check the relocatable x86-64 ELF object for one
   hidden text symbol and no relocations.  Require zero static stack use
   in the compiler's temporary ``.su`` file.  Check the disassembly for
   allowed register operations, forward branches to instruction boundaries
   and a final return.  Replace the output object only after these checks
   pass.

Use ``kbuild V=1 samples/blood/`` to inspect the command.  Kbuild tracks
the saved command, package sources, adapter Python files, build rules,
compiler paths and generated configuration.  API users also depend on the
API directory and its ``*.blood`` files.  Native glue uses ordinary Kbuild
header dependencies and the composite object links the C and Blood objects.
The rule integrates with objtool when enabled.  When changing LLVM tools
in place, use a fresh output directory: the individual utilities beside
Clang are not all prerequisites.

Checking changes
================

``python3 -B scripts/blood/test_compile.py`` exercises the adapter checks
with constructed inputs.  Also build the affected package: source checks
alone cannot predict inlining, register use or branch layout.  Inspect
``policy.o`` before the composite link with ``llvm-nm``,
``llvm-readobj --sections --relocations`` and ``llvm-objdump -d``.
Use the tool suffix matching Clang.

In the guest, look for the ``blood-v1`` and ``blood-i2c-hwmon`` suites in
the KUnit output.  The first exercises wire values, interleaved calls,
malformed requests, error handling and the step limit.  The second creates
a virtual adapter and checks temperatures, transfer failures, capabilities,
shutdown and rebinding.  For new operations, check that rejected requests
leave the output untouched and perform no I/O.  Exercise cleanup after each
successful acquisition and failure at the next step.
