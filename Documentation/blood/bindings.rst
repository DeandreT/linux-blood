.. SPDX-License-Identifier: GPL-2.0-only

========================
Writing a driver policy
========================

The driver owns the kernel interfaces.  Blood receives two integers and
returns one integer per call.  C can call the policy several times during
one callback, passing the result of each operation to the next step.
All device pointers, buffers, locks and callback registrations stay in C.

Start with a temperature reading
================================

The fixture in ``samples/blood/i2c_hwmon/`` stores signed degrees Celsius
in register zero.  Two callbacks use the same policy symbol: probe
publishes a read-only hwmon channel and a read requests an SMBus byte.
The package grants access to one exported symbol:

.. literalinclude:: ../../samples/blood/i2c_hwmon/package.blood
   :language: text

Keep the package flat.  Set ``src`` to the package directory, leave the
capability lists empty and declare only the local ``bk`` dependency.
The workspace supplies the toolchain version.  The Makefile links the
policy and the native driver into one object:

.. literalinclude:: ../../samples/blood/i2c_hwmon/Makefile
   :language: make

Use the same name for the Blood function, the ``@c_fn`` symbol,
``blood-symbol`` and the C declaration.  Prefix ``blood-entry`` with the
package name.  Give each driver a unique symbol.  Here is the policy:

.. literalinclude:: ../../samples/blood/i2c_hwmon/policy.blood
   :language: text

On a read, the first call returns a request for register zero and sets the
next program counter to 1.  The second checks the reply before interpreting
the byte.  For example, ``0xff`` means -1 degree, so the successful output
is -1000 millidegrees.  A negative transport result takes the error path
before conversion.

Bound inputs before arithmetic.  Use constant, in-range shifts and explicit
integer conversions.  ``@overflow(wrap)`` defines overflow behavior; the
driver still needs meaningful range checks.  Keep helpers small enough to
inline and control flow acyclic.  ``signal_safe: true`` selects the entry
form.  The adapter separately checks the generated code as described in
:doc:`building`.  A source expression accepted by Blood can still produce
an unsupported instruction or a stack spill.

Scalar interface, version 1
===========================

``include/linux/blood/abi.h`` and ``blood/kernel/wire.blood`` define the
internal interface.  The C declaration has the form
``extern u64 policy(u64 event, u64 reply);``.  The following fields run
from the most significant bit to the least significant bit.  Numbers
after colons are widths in bits.

.. list-table::
   :header-rows: 1
   :widths: 18 82

   * - Word
     - Fields
   * - ``event``
     - version:8, entry:8, bus:8, channel:8, pc:8, saved:16, flags:8
   * - ``reply``
     - previous operation:8, previous role:8, reserved:16, signed result:32
   * - Return
     - operation:8, role:8, resume:8, saved:16, argument:24

``bk.version``, ``bk.entry``, ``bk.bus``, ``bk.channel``, ``bk.pc`` and
``bk.flags`` take the event and return ``u8``.  ``bk.saved`` returns
``u16``.  Version is 1; flags and reserved bits are zero.  Common entries
are probe (1), temperature read (2) and work (3).  Bus IDs are SPI (1),
I2C (2), USB (3) and platform (4).  The USB sample defines its own read
entry (0x80).  The driver supplies the channel.

Each invocation starts with zero pc, saved and reply.  A successful
operation sets the next pc to ``resume`` and copies the 16-bit saved value
into the next event.  ``bk.previous_op`` and ``bk.previous_role`` return
``u8`` from the reply.  ``bk.result`` returns ``i32`` and ``bk.failed``
tests its sign.  Use a typed decoder such as ``bk.smbus_byte_result`` to
check the reply tag, reserved bits and payload range before narrowing.

``bk.request(op: u8, role: u8, resume: u8, saved: u16, arg: u32)`` returns
a ``u64``.  Operations start at 0x10, role and resume must be nonzero and
the argument must fit in 24 bits.  Use a driver-local constructor for a
private operation; the KUnit policy shows how to carry a sample across a
second request.  The driver must explicitly authorize each operation and
its continuation.  A role identifies a resource in this invocation only.

Terminal operations have zero role, resume and saved fields:

* ``bk.finish(value: i32)`` (0x01) carries a signed 24-bit value
  (-8388608 through 8388607).  Probe must finish with zero.
* ``bk.fail_errno(errno: u16)`` (0x02) carries a positive Linux error
  magnitude from 1 through 4095.  ``bk.propagate(reply)`` constructs this
  result from a negative reply.

An invalid constructor returns the all-zero word, which C rejects with
``-EPROTO``.

Available operations
====================

The table lists selected ``bk`` constructors and their native implementations
in ``include/linux/blood/``.  Each constructor takes a final ``resume: u8``
argument, omitted here.  Operation numbers are hexadecimal; roles are
decimal.  Unit success returns zero.  Each failure returns a negative
errno.  Drivers choose the subset allowed in each callback.

.. list-table::
   :header-rows: 1
   :widths: 13 37 50

   * - Op / role
     - Constructor
     - Native operation and successful result
   * - 10 / 1
     - ``acquire_ready``
     - Acquire the managed ``ready`` input; unit.
   * - 10 / 2
     - ``acquire_enable``
     - Acquire ``enable`` initially inactive and arm restoration; unit.
   * - 11 / 1
     - ``gpio_get``
     - Read logical ready state, 0 or 1.
   * - 12 / 2
     - ``gpio_set(high: bool)``
     - Set logical enable state; unit.
   * - 20 / 3
     - ``spi_read_be16(cmd: u8)``
     - ``spi_w8r16be()`` sends a command and reads a big-endian word.
   * - 30 / 4
     - ``smbus_read_word(reg: u8)``
     - SMBus word data, low byte first.
   * - 31 / 4
     - ``smbus_read_byte(reg: u8)``
     - SMBus byte data, 0 through 255.
   * - 32 / 4
     - ``i2c_read_be16(reg: u8)``
     - Seven-bit I2C register write, repeated START and big-endian word.
   * - 40 / 5
     - ``publish_temp``
     - Publish one managed, read-only ``temp1_input``; unit.
   * - 50 / 6
     - ``usb_control_read_le16``
     - Interface vendor control IN, little-endian word.
   * - 51 / 6
     - ``usb_bulk_read_le16``
     - Bound bulk IN endpoint, little-endian word.
   * - 60 / 7
     - ``clock_get``, ``clock_get_optional``
     - Managed lookup; 1 for present, 0 for optional absence.
   * - 61 / 7
     - ``clock_enable``
     - Prepare and enable the acquired clock; unit.
   * - 62 / 7
     - ``clock_rate``
     - Enabled clock rate in Hz, up to ``INT_MAX``.
   * - 70 / 8
     - ``reset_get_exclusive``, ``reset_get_optional_exclusive``
     - Managed exclusive lookup; 1 for present, 0 for optional absence.
   * - 71 / 8
     - ``reset_deassert``
     - Deassert the acquired reset; unit.
   * - 80 / 9
     - ``queue_delayed_work(delay_ms: u16)``
     - Schedule the bound work item; zero delay queues immediately.

Word reads return unsigned values in CPU order, carried in a signed
32-bit reply.  The I2C helpers check adapter functionality.  The combined
transfer rejects ten-bit addressing, PEC, SCCB and slave mode and requires
both messages to complete.  The I2C temperature sample permits only the
byte read at register zero.  Both SPI policies check readiness before
sending their bound command.  The USB sample checks status before a bulk
read.  Both USB transfers have a 500 ms timeout.

Native dispatch and lifetime
============================

Define the native dispatcher before expanding the runner macro, as in
``samples/blood/i2c_hwmon/glue.c``:

.. code-block:: c

   extern u64 bk_i2c_hwmon_step_v1(u64 event, u64 reply);

   static int bk_sensor_dispatch(struct bk_sensor *sensor,
                                 const struct bk_call *call,
                                 const struct bk_request *req);

   BK_DEFINE_RUNNER(bk_sensor_run, bk_i2c_hwmon_step_v1,
                    bk_sensor_dispatch, struct bk_sensor)

``bk_sensor_run(sensor, entry, bus, channel, &sample)`` takes three ``u8``
selectors and an ``s32`` output.  It calls both named functions directly
and keeps the step state on the C stack.  Never retain a call or request
pointer.  A new callback starts a fresh invocation.

* Check the live binding, entry, bus, channel, phase, previous reply and
  saved state.  Use ``bk_match(req, op, role, resume, arg)`` for an exact
  request with zero saved data.  Check all fields explicitly when carrying
  data.  Reject unexpected transitions with ``-EPROTO`` before any I/O.
  Fix the authorized register, command, descriptor or endpoint in C.
* Return a checked nonnegative payload or negative errno.  On an operation
  error the runner gives Blood one final notification, discards its return
  and preserves the original errno, including ``-EPROBE_DEFER``.  Fail
  returns directly without dispatch.  A nonterminal request on the eighth
  call returns ``-ELOOP`` before dispatch.
* Authorize Finish in the dispatcher without side effects.  Validate the
  phase and the signed ``bk_value(req)`` range and return zero to accept.
  Only then does the runner write the result.  Copy it to the subsystem's
  output only on success.

Run these operations in sleepable process context.  Serialize access to
the device across an entire read.  Initialize callback state before
publishing an interface: hwmon reads may start during registration.  Drop
any mutex needed by those callbacks before registration or synchronous
drain.  Check the hwmon type, attribute and channel before entering Blood.

Keep the parent state alive until all callbacks finish.  Arrange managed
resources so that reverse release removes the interface before restoring
the GPIO and releasing descriptors.  See :doc:`../driver-api/driver-model/devres`.
On USB disconnect, drain the attribute callbacks before dropping the device
reference with ``bk_usb_unbind()``.

For delayed work, initialize the item in stable device storage.  Serialize
queueing against close.  After closing producers, call
``bk_cancel_delayed_work_sync()`` outside the worker and its locks, even
if a queue attempt returned ``-EBUSY``.  Restore the reset before disabling
the clock.  Apply the same ordering on probe rollback, shutdown and
removal.  Track completed operations so each resource is released once.

.. _blood-spi-pair:

Two policies on one SPI dispatcher
==================================

``samples/blood/spi_gpio/glue.c`` uses ``BK_SPI_BIND`` to pair each
device ID with a fixed command and a named scalar entry.  The original
policy reads signed hundredths of a degree with command ``0x01``.
The second policy uses ``0x02`` for a temperature with status bits.
It is built only with ``SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST`` and matches
only the synthetic controller fixture.  See :doc:`building` for the
built-in driver and test dependencies.

The SPI device owns the managed state, GPIO descriptors and hwmon
registration.  Probe acquires ready and enable, arms cleanup before
asserting enable, then marks the state online before publishing hwmon.
The read callback holds the device's private mutex across the exchange.
Here is the second policy's decision after reading ready:

.. literalinclude:: ../../samples/blood/spi_status/policy.blood
   :language: text
   :start-at: let ready = bk.gpio_get_result(reply)
   :end-at: return bk.spi_read_be16(0x02u8, 2u8)
   :dedent: 8

If ready is low, the caller gets ``-EAGAIN`` without a transfer.
``bk_spi_read_be16()`` rejects the other binding's command with
``-EPROTO`` before I/O.  For a valid reply, the policy checks the low
four bits and sign-extends the upper twelve.  For example, ``0xfff0``
gives -1 count, or -125 millidegrees Celsius.  Only success updates the
caller's output.

On probe failure or removal, C closes reads.  Managed cleanup removes any
published hwmon interface, attempts to deassert enable and releases the
lines.  Shutdown closes reads and attempts to deassert enable immediately.
If deassertion fails, the driver warns.  Cleanup does not retry.
See ``bk_status_io_test``,
``bk_status_words_test`` and ``bk_status_shutdown_test`` in
``samples/blood/spi_gpio/kunit.c``.

.. _blood-registered:

Typed values in registered policies
====================================

The generated entry still takes two ``u64`` words and returns one.  Use
``bk.k_registration(event, reply)`` inside ``decide`` after the generated
checks.  Match the callback phase before using a driver helper.  C owns
the device, validates each request and limits the number of steps.

``registered_word`` checks the decoded counter before scaling it.  Use
``bk.k_return`` for a result that can carry an errno and ``bk.k_complete``
for signed data: a temperature below zero can be a successful reading.
``registered_bulk`` checks reserved bits before testing freshness.  Both
bindings already decode the bus word.  Use ``bk.k_le16`` or ``bk.k_be16``
only when assembling two separate octets.  A record prefix needs a
little-endian payload before it can produce a word.

Promoting a private mailbox alert
=================================

The poll mailbox sample keeps one unread word.  ``inbox_put`` always
returns ``-ENOSPC`` when full.  With ``SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST``,
the producer can explicitly call ``inbox_promote`` with separate storage
for the displaced word.  Only consume that output on success.

Edit ``decide`` in ``samples/blood/mail_promote/policy.blood`` to choose
which ordinary classes may yield.  The sample lets an alert (class
``0xa5``) replace periodic telemetry (``0x01``) and retains acknowledgements.
The ABI1 reply carries only the two high bytes, pending class first.
The owner checks for an ordinary-to-priority transition under its mutex,
returns the old word, publishes the new one and wakes listeners once.

A retired mailbox returns ``-ENODEV``, an empty one ``-EAGAIN`` and a
retain decision ``-ENOSPC``.  An invalid decision or readiness transition
returns ``-EPROTO``.  Failures leave the output and pending word unchanged
and send no wake.  Keep the private file uninstalled and use only
POLLFREE-aware listeners that never reacquire the mailbox mutex.

Coalescing stock updates
========================

Use ``SAMPLE_BLOOD_DEFERRED_UPDATE_KUNIT_TEST`` with the deferred stock
sample when each submission carries both the stock and its target.
See ``samples/blood/deferred_stock/updates.c``.  The original one-shot
sample still takes ownership of a record and waits for a separate producer.

Call ``stock_update`` from sleepable context with a complete pair and a
delay in jiffies.  C copies both fields under one mutex.  On the same
delayed work item, ``mod_delayed_work`` queues an idle item or moves a
pending deadline.  Both outcomes succeed.  A zero delay requests immediate
scheduling.  Submission acknowledges the copy; the worker decides the
result later.

An older callback that finds a later invocation pending leaves the pair
for that invocation.  Keep the work function and queue fixed and initialize
the item only once.  The worker consumes a pair under the mutex and calls
``bk_stock_order`` from ``policy.blood``.  A zero reply sets ``-ERANGE``
and preserves the previous publication.  A reply of one publishes an
order of zero.  A rejected replacement never revives the superseded pair.

One teardown owner calls ``update_close`` outside the callback.  Once
``stock_seal`` closes admission under the mutex, submissions return
``-ESHUTDOWN``.  Choose ``STOCK_FLUSH`` to run the last outstanding pair
now and wait for its result.  Choose ``STOCK_DISCARD`` to invalidate an
unconsumed pair and record ``-ECANCELED``.  This includes a callback that
has started but has yet to claim the pair.  If the worker won the mutex
and committed, discard cannot undo its publication.

Drop the mutex before joining.  The fixture releases its test barrier
between sealing and joining.  Read the final status and published pair
after the join.  Keep storage alive until close returns and all producers
have stopped accessing it.

Remove the newest queued record
===============================

With ``SAMPLE_BLOOD_LIST_TAIL_KUNIT_TEST`` enabled, give a ``BK_LIST``
runner ``BK_COLLECTION_LIST_TAIL`` explicitly. Even ``BK_COLLECTION_ALL``
excludes it. See ``samples/blood/list_tail/policy.blood``. In sleepable
context, use ``bk.list_pop_back(1u8)`` at step zero, then read
``bk.collection_key(reply)`` and ``bk.collection_value(reply)`` before
Finish. No key or walk is required. An empty main list returns ``-ENOENT``.
Staged records become eligible only after splice. A pop clears the cursor;
seek again before Next or Unlink.

The mutex protects a temporary copy. Tail selection takes constant time;
copying still allocates and can fail with ``-ENOMEM``. Only a successful
Finish with no staged records commits. On error the original queue and
output survive. C releases the removed copy; Blood receives only scalars.

Defer a sender that does not fit
================================

Enable ``SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST`` with the collection tests.
The tail removal option is independent. In sleepable context, call
``defer_head`` with a private ``BK_LIST``, available bytes as the channel,
``BIT(BK_SEEK) | BK_COLLECTION_LIST_DEFER``, and a separate result integer.
Keep the owner alive through all calls. The sample uses a unique byte key
per sender and a byte value for its requested space.

``samples/blood/list_defer/policy.blood`` considers just the current head.
For a budget of 30, the queue (8,80), (2,20), (4,40) becomes (2,20),
(4,40), (8,80). A result of 1 means the sender was deferred, even if alone.
A result of 0 leaves a fitting head in place. An empty queue returns
``-ENOENT``. No sender is consumed. Bound any scan by the original count
so an entirely blocked queue cannot cycle forever. This illustrates the
reordering in ``ipc/msg.c:ss_wakeup`` without using IPC objects or wakeups.

Use ``bk.list_move_back(key, resume)`` for an already known key. Command
20 requires its own grant. It returns zero even for the current tail.
A missing or staged-only key returns ``-ENOENT``. Seek again before Next
or Unlink. The move searches the active main list and relinks the same
node without changing the ownership list, count, data or pending order.
The transaction still copies committed records on entry. Copy failure,
a later error or a declined transaction preserves the committed queue.
Finish requires an empty staging list. No record identity survives as
a caller-visible handle.

Assign a positive descriptor to a byte
======================================

Enable ``SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST`` with the collection tests.
See ``samples/blood/xa_cyclic/policy.blood`` and ``register_byte`` in
``samples/blood/xa_cyclic_test/tests.c``. Create a private ``BK_XARRAY``
with a record limit from 1 to 32. Keep the owner alive while callers run,
use sleepable context and stop all callers before destruction.

Grant ``BK_COLLECTION_XA_CYCLIC`` alone. The sample passes the byte in the
channel. At step zero ``bk.xa_alloc_cyclic(value, 1u8)`` requests insertion.
Finish with the exact positive ID returned by that request, or decline.
The wrapper publishes the ID only after the transaction commits. On error
the caller's previous output, records and next search position survive.

Descriptors run from 1 through the owner's limit, inclusive. Search starts
at 1 and continues from the successor of the last assigned ID, wrapping
and skipping occupied keys. For a limit of three, allocate 1 and 2, erase
1, then allocate again: the result is 3. The following allocation gets 1.
An ID may be reused after removal. It carries no generation or reference.

Ordinary explicit keys still range from 0 through 255. They share the same
record count and never advance the allocation position. A full store returns
``-ENOSPC`` even when an explicit key outside the descriptor range occupies
a slot. Use separate ordinary grants to look up, replace or erase records.
The value can be any byte, including zero. No real watch or file is created.

Return a saved bitmap allocation
================================

``SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST`` enables the private example in
``samples/blood/bitmap_release_test/tests.c``. Keep one bitmap per caller.
Serialize its use from allocation through return, in sleepable context.
Keep the owner alive until all calls finish. Only the trusted caller knows
which allocation is still live. Set bits cannot establish ownership.

``take_run`` saves the committed result from ``collection_slots`` channel
5: ``first * 256 + length``. ``give_back_eight`` accepts the eight-slot
result only. Use ordinary single-ID erase for a one-slot fallback. Never
reuse a saved result after the allocation has been returned or reassigned.

``bk_bitmap_release_begin`` binds the saved start and length to a single
transaction. The ordinary begin function cannot grant this command. The
sample puts the start in the event channel and calls
``bk.bitmap_release_run(first, 8u8, 1u8)``. The backend requires zero in
the low argument byte and validates the entire nonempty half-open interval
against the current bitmap size before clearing anything. A different
in-bounds span fails with ``-EACCES``. A hole returns ``-ENOENT``.

Finish with the exact packed span. Success removes that many IDs, leaves
neighbors untouched and invalidates iteration. The caller retires its
saved result and reports the returned span only after commit. On error
the committed bitmap, count, saved result and output remain unchanged.
Investigate inconsistent records before any further use.

Replace a growable private buffer
=================================

Use ``bk.file_replace_event`` for channel 9 and request a limit of 1 to
256 bytes with ``bk.file_replace``.  Resume with ``bk.file_replace_complete``.
The owner in ``samples/blood/file_replace/`` requires a successful Finish
before it changes the record.  A write larger than the grant fails with
``-EMSGSIZE`` and leaves the old record intact.  Fixed record grants and
offset edits cannot authorize this operation.

The caller keeps the open and its separate kernel vectors alive throughout
the call.  The owner clears the length under its mutex before reserving
space for the whole input.  If the input exceeds capacity, reserve the
larger of twice the capacity and the input length.  A reservation may
reach 510 bytes; the 256-byte input limit still applies.  On growth
failure the record stays empty and
the position and source cursor stay put.  Otherwise the copied prefix
becomes the entire record and the position resets to zero, even for an
empty input or zero progress.  Only the logical length is readable.
Closing the private open frees its storage.  No file is published.

Deliver a scalar GET snapshot
=============================

Use ``bk.file_get()`` on the existing GET channel.  The file binding
checks the complete command, open state, read mode and policy grant
before reading the scalar.  Keep the file alive for the whole operation.
The native owner takes a four-byte snapshot under the per-open mutex.
It releases the mutex before copying the local word to the destination.
A later SET can therefore finish during delivery without changing the
snapshot.  The next GET observes the updated value.

``__BK_FILE_GET`` binds the copy directly at the call site.  A nonzero
residual returns ``-EFAULT``.  GET neither rolls back a delivered prefix
nor writes the scalar back.  The private ``file_get`` caller uses RAM
to check these rules; it passes no address or payload to Blood.
