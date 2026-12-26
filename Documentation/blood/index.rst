.. SPDX-License-Identifier: GPL-2.0-only

========================
Blood kernel development
========================

Experimental Blood support lets a C driver call a freestanding integer
function.  For example, a temperature policy can request a register read,
interpret the signed byte returned by the driver and report millidegrees
Celsius.  The driver checks the request, performs the transfer and manages
the device for the entire callback.

Start with ``samples/blood/minimal/`` for a single calculation, then follow
``samples/blood/i2c_hwmon/`` for a complete request and reply.  Use dedicated
test configurations and simulated devices only.  The samples define fixture
protocols and make no claims about physical devices.

.. toctree::
   :maxdepth: 2

   building
   bindings
