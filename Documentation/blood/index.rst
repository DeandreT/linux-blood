.. SPDX-License-Identifier: GPL-2.0-only

========================
Blood kernel development
========================

Experimental Blood support lets a C driver call a freestanding integer
function.  For example, a temperature policy can request a register read,
interpret the signed byte returned by the driver and report millidegrees
Celsius.  The driver checks the request, performs the transfer and manages
the device for the entire callback.

The version 1 request and reply ABI is internal to the kernel.  It does
not define a userspace interface.

For a first build, follow :doc:`building` through the
``samples/blood/minimal/`` target.  Kbuild uses the offline Blood 0.0.23
compiler and LLVM for x86-64.  Use a fresh output directory.  Building
the sample objects does not load the module.

Limit testing to an isolated, single-CPU QEMU TCG guest with simulated
devices.  Physical hardware, PCI and SMP are outside the scope of these
examples.

Choose a policy interface
=========================

Scalar policy
   For a calculation, start with ``samples/blood/minimal/policy.blood``.
   For a driver that owns its callback sequence, follow the version 1
   request and reply in :doc:`bindings`.  The :ref:`blood-spi-pair`
   example shows how two policies share a native dispatcher.

Registered driver
   When an existing driver template fits, compare the SMBus word read in
   ``samples/blood/registered_word/driver.json`` with ``decide`` in the
   adjacent ``policy.blood``.  ``scripts/Makefile.blood-driver``
   generates the binding and scalar entry.  See :ref:`blood-registered`.

Records and readers
   See :doc:`records` to keep samples across calls or make a decision
   while C protects a published value.

Scoped direct calls
   For the built-in snapshot and proposal example, read
   ``scripts/blood/calls/scoped/consumers/alarm.blood`` alongside
   ``samples/blood/author_profile/scope.c``.  C checks the calling task
   and token, then rechecks permissions before committing a proposal.
   The token is valid only during that invocation.  The default-off
   ``SAMPLE_BLOOD_SCOPED_VALUE`` requires the KUnit, frame pointer and
   objtool conditions in ``samples/blood/Kconfig`` and
   the separate LLVM 23.1.7 rules in ``scripts/Makefile.blood-calls``.
   Only the calls defined by this profile are available.

Further reading
===============

.. toctree::
   :maxdepth: 2

   building
   bindings
   records
