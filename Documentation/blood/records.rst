.. SPDX-License-Identifier: GPL-2.0-only

=================================
Owned records and protected reads
=================================

Choose by how long the data must live.  To keep, reorder or edit samples
across calls, let C own a copy of each record.  To choose a queue from
one immutable publication, keep the read section open through the decision.
These are independent KUnit examples.  Both pass scalar values to Blood;
neither gives the policy a kernel pointer.

Keep a window of samples
========================

Start with ``sample_window()`` in ``samples/blood/record_test/tests.c``.
After ``rv_init(v)``, ``window(v, 0, WINDOW_SEED, &out)`` runs this branch
of ``bk_record_window_v1()`` in ``samples/blood/record_window/policy.blood``:

.. literalinclude:: ../../samples/blood/record_window/policy.blood
   :language: text
   :lines: 13-23
   :dedent: 4

Each ``offer()`` asks C to allocate a record and copy the tag and value.
A successful push moves that reference into the vector.  ``slice(0, 2)``
covers both records.  ``get()`` takes a relative offset, so offset 1
returns tag 7 and value 90.  The call returns zero and writes 90 to
``out``.  See ``RecordStep`` and ``RecordSlice`` in
``blood/kernel/record_vector.blood``.

Use sleepable context.  ``RV_BIND`` in ``samples/blood/record_test/records.h``
holds the owner's mutex across the calls, including allocations.
``rv_dispatch()`` in the adjacent ``records.c`` checks operation rights
(``-EACCES``).  A slice belongs to one invocation.  Call
``RecordSlice.end()`` before editing in the same invocation:
an active borrow or an extra reference to the target prevents the edit
(``-EBUSY``).  A stale generation or wrong borrower gives ``-ESTALE``
on lookup.  The binding expires the slice before unlocking, even on error.

Check ``record_refused()`` before offering another record.  On the full
window, channel 1 gets a positive refusal from ``push(false)``.  It peeks
at the pending value 60, reserves four slots and inserts at index 1.
If growth fails with ``-ENOMEM``, the output stays unchanged but the
offer remains.  Retry the reserve and insert operations on the pending
offer, or discard it.  Restarting channel 1 attempts a second offer and
returns ``-EBUSY``.  Earlier operations are not rolled back.  See
``allocation_errors()`` and ``recover_offer()``.
After callers finish, ``rv_close()`` drops the vector, offer and pin
references and frees the array.  Keep the owner alive through close.

Recover the missing middle sample
=================================

Enable ``SAMPLE_BLOOD_RECORD_PENDING_KUNIT_TEST`` with the vector sample.
See ``samples/blood/record_test/pending.c`` and
``samples/blood/rv_pending/policy.blood``.  This private binding covers
one ordered insertion between (2, 40) and (7, 90) in a full two-slot
window.  Use sleepable context and keep the same initialized owner alive
through every call.  Stop using grants before freeing or reinitializing it.

Call ``late_sample`` once with fresh grant storage.  It runs the original
channel 1 under the owner mutex.  On ``-ENOMEM`` check whether a grant
was issued: allocation of the offer itself can also fail.  Only a failed
growth with the new offer still present records the owner, generation,
non-reused record ID and the exact peek, reserve and insert permissions.
Keep the grant private to C and retain it unchanged across attempts.

Use ``recover_sample`` with that grant and a separate result integer.
Channel 4 asks for the pending tag and value using ``RecordStep.peek``.
Blood checks both fields as a ``RecordValue`` and selects index 1.
C checks the grant, reply and terminal request under one mutex before
calling ``rv_insert`` with growth enabled.  On success the result is 1
(the index), capacity becomes three and the generation advances once.
The original record moves into the vector; existing pins stay valid.
The original channel 1 still reserves four slots on its normal path.

On growth failure the array, offer, generation and output stay intact.
A changed generation or a new offer with identical contents invalidates
the grant.  A missing offer returns ``-ENOENT`` at the same generation.
To abandon recovery, close the owner after callers have finished.

Read a published route
======================

Start with a zeroed, stable ``struct bk_rcu_view``.  Serialize management
and publish once with ``bk_view_open()``.  The policy in
``samples/blood/view_route/policy.blood`` uses ``sleepable_view()``
from ``blood/kernel/rcu_view.blood``:

.. literalinclude:: ../../samples/blood/view_route/policy.blood
   :language: text
   :lines: 5-

``BK_VIEW_BIND`` in ``include/linux/blood/rcu_view.h`` checks the entry
request against the bound domain.  For ``BK_VIEW_SRCU`` it takes the
SRCU read lock, looks up the word, copies it into the reply and calls
the policy again before unlocking.  ``srcu_route()`` in
``samples/blood/rcu_serial/tests.c`` publishes ``0x00fe``.  Input 0
selects queue 254; input 1 selects a disabled route (``-ENODEV``).
Other inputs and a mismatched domain give ``-EINVAL``.  The separate
``classic_band()`` example uses classic RCU.  Do not sleep in that read
section.  Only the SRCU binding permits the test pause.

Revocation removes visibility before freeing the word.  See
``retained_route()`` and ``cancelled_route()`` in
``samples/blood/srcu_overlap/tests.c``.  In ``observe_revoke()``, a reader
pauses after lookup but before copying ``0x2507``.  After
``bk_view_revoke()``, a fresh lookup gets ``-ENOENT``.  The paused
reader can still return queue 37 for input 1, or ``-ECANCELED`` if the
fixture cancels the read.  A second revoke returns ``-EALREADY``.

Stop admitting callers, release any paused reader and join all callers
before ``bk_view_close()``.  Never wait for a grace period while the
reader waits for you.  Close runs in sleepable context, revokes if needed,
waits for a grace period, drains SRCU callbacks before SRCU cleanup and
waits for the drop completion in either domain.  Only then may the owner
be freed.  A read on a closed owner returns ``-ESHUTDOWN``.
