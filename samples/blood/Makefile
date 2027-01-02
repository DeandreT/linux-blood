# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_SAMPLE_BLOOD_MINIMAL) += minimal/

# Driver-specific KUnit tests build with their built-in driver.
obj-$(CONFIG_SAMPLE_BLOOD_I2C_HWMON) += i2c_hwmon/
obj-$(CONFIG_SAMPLE_BLOOD_SPI_GPIO) += spi_gpio/
obj-$(CONFIG_SAMPLE_BLOOD_SPI_GPIO_KUNIT_TEST) += spi_status/
obj-$(CONFIG_SAMPLE_BLOOD_USB_METER) += usb_meter/
obj-$(CONFIG_SAMPLE_BLOOD_PLATFORM_WORK) += platform_work/

obj-$(CONFIG_SAMPLE_BLOOD_KUNIT_TEST) += kunit/

obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_I2C) += registered_i2c/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_WORD) += registered_word/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_PLATFORM) += registered_platform/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_NOW) += registered_now/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_I2C_KUNIT_TEST) += registration_i2c_test/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTRATION_PLATFORM_KUNIT_TEST) += registration_platform_test/
obj-$(CONFIG_BLOOD_REG_KUNIT_TEST) += reg_kunit/

obj-$(CONFIG_SAMPLE_BLOOD_PLATFORM_CLIENT) += platform_client/
obj-$(CONFIG_SAMPLE_BLOOD_CLIENT_ROUTE_KUNIT_TEST) += client_route/
obj-$(CONFIG_SAMPLE_BLOOD_OWNED) += owned/
obj-$(CONFIG_SAMPLE_BLOOD_OWNED_KUNIT_TEST) += owned_bytes/
obj-$(CONFIG_SAMPLE_BLOOD_AUTHOR_ASSERT) += author_assert/ bkt_bytes/ bkt_index/
obj-$(CONFIG_SAMPLE_BLOOD_LIFECYCLE_KUNIT_TEST) += life_series/ life_palette/ life_test/
obj-$(CONFIG_SAMPLE_BLOOD_LIMITS_KUNIT_TEST) += limits/
obj-$(CONFIG_BLOOD_SYNC_KUNIT_TEST) += sync_kunit/
obj-$(CONFIG_SAMPLE_BLOOD_DEVICES) += devices/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_CONTROL) += registered_control/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_BULK) += registered_bulk/
obj-$(CONFIG_SAMPLE_BLOOD_DIRECT_RESOURCE) += direct_resource/
obj-$(CONFIG_SAMPLE_BLOOD_SCOPED_VALUE) += author_profile/
obj-$(CONFIG_SAMPLE_BLOOD_REGISTERED_USB_KUNIT_TEST) += registration_usb_test/
obj-$(CONFIG_SAMPLE_BLOOD_KUNIT_DECLARATIONS) += bkt_bias/ bkt_flags/ bkt_controls/
obj-$(CONFIG_SAMPLE_BLOOD_FILES_KUNIT_TEST) += files/
obj-$(CONFIG_SAMPLE_BLOOD_SERDEV_KUNIT_TEST) += serdev/
obj-$(CONFIG_BLOOD_TIMING_KUNIT_TEST) += timing_clock/ timing_jobs/
obj-$(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) += collection_slots/
obj-$(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) += collection_index/
obj-$(CONFIG_SAMPLE_BLOOD_COLLECTIONS_KUNIT_TEST) += collections_test/
obj-$(CONFIG_SAMPLE_BLOOD_CONTROL_DEBUG_KUNIT_TEST) += control_debug/
obj-$(CONFIG_SAMPLE_BLOOD_CONTROL_CONFIG_KUNIT_TEST) += control_config/
obj-$(CONFIG_SAMPLE_BLOOD_FOUNDATIONS) += foundations/
obj-$(CONFIG_SAMPLE_BLOOD_PAGES_KUNIT_TEST) += pages/
obj-$(CONFIG_SAMPLE_BLOOD_INTERRUPTS_KUNIT_TEST) += irq_events/
obj-$(CONFIG_SAMPLE_BLOOD_INTERRUPTS_KUNIT_TEST) += dma_frames/
obj-$(CONFIG_SAMPLE_BLOOD_INTERRUPTS_KUNIT_TEST) += interrupts_test/
obj-$(CONFIG_SAMPLE_BLOOD_FW_KUNIT_TEST) += fw_inventory/ fw_identity/ fw_fixture/
obj-$(CONFIG_SAMPLE_BLOOD_LOGGING_KUNIT_TEST) += logging/
obj-$(CONFIG_SAMPLE_BLOOD_POWER_KUNIT_TEST) += power_drive/ power_curve/ power_test/
obj-$(CONFIG_SAMPLE_BLOOD_EXECUTION_KUNIT_TEST) += exec_masks/ exec_tasks/ execution_test/
obj-$(CONFIG_SAMPLE_BLOOD_SPIN_CELL_KUNIT_TEST) += spin_budget/ spin_latch/ spin_cell/
obj-$(CONFIG_SAMPLE_BLOOD_RCU_VIEW_KUNIT_TEST) += view_band/ view_route/ rcu_view/
obj-$(CONFIG_SAMPLE_BLOOD_BLOCK_KUNIT_TEST) += block_scratch/
obj-$(CONFIG_SAMPLE_BLOOD_BLOCK_KUNIT_TEST) += block_sealed/
obj-$(CONFIG_SAMPLE_BLOOD_BLOCK_KUNIT_TEST) += block_test/
obj-$(CONFIG_SAMPLE_BLOOD_BLOCK_COMPLETION_KUNIT_TEST) += block_completion/
obj-$(CONFIG_SAMPLE_BLOOD_NETWORK_KUNIT_TEST) += network/
obj-$(CONFIG_SAMPLE_BLOOD_CPUPOLICY_KUNIT_TEST) += cp_capacity/ cp_budget/ cp_policy_test/
obj-$(CONFIG_SAMPLE_BLOOD_FWCTL_KUNIT_TEST) += fwctl_capacity/ fwctl_health/ fwctl_test/
ifdef CONFIG_SAMPLE_BLOOD_REGMAP_KUNIT_TEST
obj-$(CONFIG_BLOOD_GUEST_REGMAP) += rm_gain/ rm_alarm/
obj-y += rm_test/
endif
obj-$(CONFIG_SAMPLE_BLOOD_INDUSTRIAL_KUNIT_TEST) += industrial_data/ industrial_calibration/ industrial_test/
obj-$(CONFIG_SAMPLE_BLOOD_INDUSTRIAL_DISABLED_KUNIT_TEST) += industrial_test/
obj-$(CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST) += rm_gain/ rm_alarm/
obj-$(CONFIG_SAMPLE_BLOOD_SENSOR_CHAIN_KUNIT_TEST) += industrial_data/ industrial_calibration/ sensor_chain/
obj-$(CONFIG_SAMPLE_BLOOD_FENCE_KUNIT_TEST) += fence_reader/ fence_writer/ fence_test/
obj-$(CONFIG_SAMPLE_BLOOD_CONTEXT_OWNER_KUNIT_TEST) += context_size/
obj-$(CONFIG_SAMPLE_BLOOD_CONTEXT_OWNER_KUNIT_TEST) += context_presence/
obj-$(CONFIG_SAMPLE_BLOOD_CONTEXT_OWNER_KUNIT_TEST) += context_test/
obj-$(CONFIG_SAMPLE_BLOOD_TABLE_OWNER_KUNIT_TEST) += table_sizes/ table_width/ table_test/
obj-$(CONFIG_SAMPLE_BLOOD_RCU_SERIAL_KUNIT_TEST) += view_route/ view_band/ rcu_serial/

obj-$(CONFIG_SAMPLE_BLOOD_RECORD_VECTOR_KUNIT_TEST) += record_window/ record_jobs/ record_test/
obj-$(CONFIG_SAMPLE_BLOOD_SRCU_OVERLAP_KUNIT_TEST) += view_route/ srcu_overlap/
obj-$(CONFIG_SAMPLE_BLOOD_PLATFORM_OF_KUNIT_TEST) += of_rate/ platform_of/
obj-$(CONFIG_SAMPLE_BLOOD_SPANPOOL_KUNIT_TEST) += spanpool/ journal_pair/ span_workspace/ spanpool_test/
obj-$(CONFIG_SAMPLE_BLOOD_STATIC_BRANCH_KUNIT_TEST) += static_branch/
obj-$(CONFIG_SAMPLE_BLOOD_CHECKED_PROJECTION_KUNIT_TEST) += packing_slip/
obj-$(CONFIG_SAMPLE_BLOOD_FILE_SET_KUNIT_TEST) += files/record/ files/window/ file_set/
obj-$(CONFIG_SAMPLE_BLOOD_TIMING_RETRY_KUNIT_TEST) += timing_retry/
obj-$(CONFIG_SAMPLE_BLOOD_FILE_EXACT_KUNIT_TEST) += file_exact/
ifneq ($(CONFIG_SAMPLE_BLOOD_FILE_SET_KUNIT_TEST),y)
obj-$(CONFIG_SAMPLE_BLOOD_FILE_EXACT_KUNIT_TEST) += file_set/bounded/
endif
obj-$(CONFIG_SAMPLE_BLOOD_FILE_SNAPSHOT_KUNIT_TEST) += file_snapshot/
obj-$(CONFIG_SAMPLE_BLOOD_FILE_OFFSET_KUNIT_TEST) += file_offset/
obj-$(CONFIG_SAMPLE_BLOOD_FILE_REPLACE_KUNIT_TEST) += file_replace/
ifneq ($(CONFIG_SAMPLE_BLOOD_FILE_SET_KUNIT_TEST),y)
obj-$(CONFIG_SAMPLE_BLOOD_FILE_GET_KUNIT_TEST) += files/record/
endif
ifneq ($(CONFIG_SAMPLE_BLOOD_FILE_SNAPSHOT_KUNIT_TEST),y)
obj-$(CONFIG_SAMPLE_BLOOD_FILE_GET_KUNIT_TEST) += file_snapshot/receipt/
endif
obj-$(CONFIG_SAMPLE_BLOOD_FILE_GET_KUNIT_TEST) += file_get/
obj-$(CONFIG_SAMPLE_BLOOD_POLL_KUNIT_TEST) += poll_mailbox/
obj-$(CONFIG_SAMPLE_BLOOD_MAIL_PROMOTE_KUNIT_TEST) += mail_promote/
obj-$(CONFIG_SAMPLE_BLOOD_DEFERRED_KUNIT_TEST) += deferred_stock/
obj-$(CONFIG_SAMPLE_BLOOD_SRCU_REPLACE_KUNIT_TEST) += view_route/ srcu_replace/
# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_SAMPLE_BLOOD_IRQ_HANDOFF_KUNIT_TEST) += irq_lanes/ irq_bucket/ irq_handoff/
obj-$(CONFIG_SAMPLE_BLOOD_THERM_READ_KUNIT_TEST) += therm_read/
obj-$(CONFIG_SAMPLE_BLOOD_VIRTUAL_SCAN_KUNIT_TEST) += virtual_blank/ virtual_count/ virtual_scan/
obj-$(CONFIG_SAMPLE_BLOOD_BITMAP_IDS_KUNIT_TEST) += id_offer/ id_capacity/ bitmap_ids/
obj-$(CONFIG_SAMPLE_BLOOD_FD_LIFETIME_KUNIT_TEST) += fd_parity/ fd_floor/ fd_lifetime/
obj-$(CONFIG_SAMPLE_BLOOD_SCOPED_MUTEX_KUNIT_TEST) += mutex_update/ mutex_sample/ scoped_mutex/
obj-$(CONFIG_SAMPLE_BLOOD_TIMER_FOLLOWUP_KUNIT_TEST) += timer_followup/
obj-$(CONFIG_SAMPLE_BLOOD_SYNC_CREDIT_KUNIT_TEST) += credit_urgent/ credit_idle/ sync_credit/
obj-$(CONFIG_SAMPLE_BLOOD_REFERENCE_ARGS_KUNIT_TEST) += ref_channel/ ref_interval/ ref_args/
obj-$(CONFIG_SAMPLE_BLOOD_ITER_PREFIX_KUNIT_TEST) += iter_delimiter/ iter_length/ iter_prefix/
obj-$(CONFIG_SAMPLE_BLOOD_MAPLE_OFFER_KUNIT_TEST) += maple_relocate/ maple_decline/ maple_offer/
obj-$(CONFIG_SAMPLE_BLOOD_MATCH_PROFILE_KUNIT_TEST) += profile_rate/ profile_window/ match_profile/
obj-$(CONFIG_SAMPLE_BLOOD_RB_PRUNE_KUNIT_TEST) += rb_expiry/ rb_depleted/ rb_prune/
obj-$(CONFIG_SAMPLE_BLOOD_RECORD_EXCHANGE_KUNIT_TEST) += rv_priority/ rv_correction/
obj-$(CONFIG_SAMPLE_BLOOD_RECORD_PENDING_KUNIT_TEST) += rv_pending/
obj-$(CONFIG_SAMPLE_BLOOD_LIST_TAIL_KUNIT_TEST) += list_tail/ list_tail_test/
obj-$(CONFIG_SAMPLE_BLOOD_LIST_DEFER_KUNIT_TEST) += list_defer/ list_defer_test/
obj-$(CONFIG_SAMPLE_BLOOD_XA_CYCLIC_KUNIT_TEST) += xa_cyclic/ xa_cyclic_test/
obj-$(CONFIG_SAMPLE_BLOOD_BITMAP_RELEASE_KUNIT_TEST) += bitmap_release/ bitmap_release_test/
