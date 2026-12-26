// SPDX-License-Identifier: GPL-2.0-only
/* A private serdev controller. No tty, UART, firmware overlay or physical port. */
#include <kunit/test.h>
#include <linux/blood/serdev.h>
#include <linux/completion.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/workqueue.h>

extern u64 bk_serial_echo_step_v1(u64 event, u64 reply);
extern u64 bk_serial_filter_step_v1(u64 event, u64 reply);

BK_DEFINE_SERIAL_RUNNER(sd_echo, bk_serial_echo_step_v1)
BK_DEFINE_SERIAL_RUNNER(sd_filter, bk_serial_filter_step_v1)

#define SD_COMPAT	"blood-kunit,private-serial-v1"
#define SD_DEADLINE	msecs_to_jiffies(3000)

/* Permanent, detached nodes. Never attach these to of_root or the live tree. */
static struct property sd_compat = {
	.name = "compatible",
	.value = SD_COMPAT,
	.length = sizeof(SD_COMPAT),
};
static struct device_node sd_parent;
static struct device_node sd_child = {
	.name = "endpoint",
	.full_name = "endpoint",
	.properties = &sd_compat,
	.parent = &sd_parent,
};
static struct device_node sd_parent = {
	.name = "blood-serial",
	.full_name = "blood-serial",
	.child = &sd_child,
};

enum sd_fault {
	SD_OK,
	SD_OPEN_FAIL,
	SD_RATE_MISMATCH,
	SD_PARITY_FAIL,
	SD_WRITE_FAIL,
	SD_STALL,
	SD_PARTIAL,
};

/* Allocated as part of the controller, so the drain gate outlives every bind. */
struct sd_port {
	struct serdev_controller *ctrl;
	struct mutex gate;
	struct completion probed;
	struct completion admitted;
	struct completion resume;
	struct completion draining;
	struct completion closed;
	struct work_struct rx_work;
	struct work_struct detach_work;
	enum sd_fault fault;
	bool filter;
	bool opened;
	bool live;
	bool pause_delivery;
	int probe_status;
	int rx_status;
	size_t received;
	unsigned int opens;
	unsigned int closes;
	unsigned int baud;
	enum serdev_parity parity;
	bool flow;
	unsigned int writes;
	unsigned int waits;
	unsigned int flushes;
	long wait_timeout;
	u8 tx[32];
	size_t used;
	size_t chunk;
	char trace[16];
	size_t trace_len;
};

/* Gate held. Record attempts, including a rejected operation, before returning. */
static void sd_record(struct sd_port *port, char step)
{
	if (port->trace_len < sizeof(port->trace) - 1)
		port->trace[port->trace_len++] = step;
}

static int sd_open(struct serdev_controller *ctrl)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'O');
	port->opens++;
	if (port->fault == SD_OPEN_FAIL)
		return -EACCES;
	if (port->opened)
		return -EBUSY;
	port->opened = true;
	return 0;
}

static void sd_close(struct serdev_controller *ctrl)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'C');
	port->opened = false;
	port->closes++;
	complete(&port->closed);
}

static unsigned int sd_baud(struct serdev_controller *ctrl, unsigned int speed)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'B');
	port->baud = port->fault == SD_RATE_MISMATCH ? speed / 2 : speed;
	return port->baud;
}

static int sd_parity(struct serdev_controller *ctrl, enum serdev_parity parity)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'P');
	if (port->fault == SD_PARITY_FAIL)
		return -EOPNOTSUPP;
	port->parity = parity;
	return 0;
}

static void sd_flow(struct serdev_controller *ctrl, bool enabled)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'F');
	port->flow = enabled;
}

static ssize_t sd_write(struct serdev_controller *ctrl, const u8 *buf, size_t count)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);
	size_t n = min(count, port->chunk);

	sd_record(port, count <= 9 ? '0' + count : '?');
	if (!port->opened)
		return -ENODEV;
	port->writes++;
	if (port->fault == SD_WRITE_FAIL && port->writes > 1)
		return -EIO;
	if (port->fault == SD_STALL && port->writes > 1)
		return 0;
	if (n > sizeof(port->tx) - port->used)
		return -ENOSPC;
	memcpy(port->tx + port->used, buf, n);
	port->used += n;
	/* The wakeup is synchronous and never sleeps or takes the receive gate. */
	if (n < count && port->fault != SD_PARTIAL)
		serdev_controller_write_wakeup(ctrl);
	return n;
}

static void sd_wait(struct serdev_controller *ctrl, long timeout)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	sd_record(port, 'W');
	port->waits++;
	port->wait_timeout = timeout;
}

static void sd_flush(struct serdev_controller *ctrl)
{
	struct sd_port *port = serdev_controller_get_drvdata(ctrl);

	/* This sink transmits immediately. Keep the history for assertions. */
	sd_record(port, 'D');
	port->flushes++;
}

static const struct serdev_controller_ops sd_controller_ops = {
	.open = sd_open,
	.close = sd_close,
	.set_baudrate = sd_baud,
	.set_parity = sd_parity,
	.set_flow_control = sd_flow,
	.write_buf = sd_write,
	.wait_until_sent = sd_wait,
	.write_flush = sd_flush,
};

static int sd_run(struct sd_port *port, struct bk_sd_call *io, u8 channel, s32 *value)
{
	if (port->filter)
		return sd_filter(io, BK_SD_ENTRY, BK_SD_BUS, channel, value);
	return sd_echo(io, BK_SD_ENTRY, BK_SD_BUS, channel, value);
}

static size_t sd_receive(struct serdev_device *sdev, const u8 *data, size_t count)
{
	struct sd_port *port = serdev_device_get_drvdata(sdev);
	struct bk_sd_call io = {
		.sdev = sdev,
		.rx = data,
		.len = min_t(size_t, count, BK_SD_WINDOW),
	};
	s32 accepted;

	lockdep_assert_held(&port->gate);
	if (!count)
		return 0;
	port->rx_status = sd_run(port, &io, BK_SD_RX, &accepted);
	return port->rx_status ? 0 : accepted;
}

static const struct serdev_device_ops sd_client_ops = {
	.receive_buf = sd_receive,
	.write_wakeup = serdev_device_write_wakeup,
};

/* The sole RX producer checks admission before serdev dereferences its ops. */
static size_t sd_deliver(struct sd_port *port, const u8 *data, size_t count)
{
	guard(mutex)(&port->gate);
	if (!port->live)
		return 0;
	/* Hold an admitted delivery before entering any serdev callback. */
	if (port->pause_delivery) {
		complete(&port->admitted);
		if (!wait_for_completion_timeout(&port->resume, SD_DEADLINE))
			return 0;
	}
	return serdev_controller_receive_buf(port->ctrl, data, count);
}

static void sd_disconnect(struct serdev_device *sdev)
{
	struct sd_port *port = serdev_controller_get_drvdata(sdev->ctrl);

	complete(&port->draining);
	guard(mutex)(&port->gate);
	if (!port->live)
		return;
	port->live = false;
	serdev_device_close(sdev);
	serdev_device_set_client_ops(sdev, NULL);
	serdev_device_set_drvdata(sdev, NULL);
}

static int sd_probe(struct serdev_device *sdev)
{
	struct bk_sd_call io = { .sdev = sdev };
	struct sd_port *port;
	s32 result;
	int ret;

	if (sdev->ctrl->ops != &sd_controller_ops || sdev->dev.of_node != &sd_child ||
	    sdev->ctrl->dev.of_node != &sd_parent || sdev->ctrl->serdev != sdev ||
	    device_has_driver_override(&sdev->dev))
		return -ENODEV;
	port = serdev_controller_get_drvdata(sdev->ctrl);
	guard(mutex)(&port->gate);
	serdev_device_set_drvdata(sdev, port);
	serdev_device_set_client_ops(sdev, &sd_client_ops);
	ret = serdev_device_open(sdev);
	if (ret)
		goto clear;
	ret = sd_run(port, &io, BK_SD_SETUP, &result);
	if (ret) {
		serdev_device_close(sdev);
		goto clear;
	}
	port->live = true;
	goto done;
clear:
	serdev_device_set_client_ops(sdev, NULL);
	serdev_device_set_drvdata(sdev, NULL);
done:
	port->probe_status = ret;
	complete(&port->probed);
	return ret;
}

static const struct of_device_id sd_ids[] = {
	{ .compatible = SD_COMPAT },
	{}
};

static struct serdev_device_driver sd_driver = {
	.driver = {
		.name = "bk-private-serial",
		.of_match_table = sd_ids,
		.suppress_bind_attrs = true,
	},
	.probe = sd_probe,
	.remove = sd_disconnect,
	.shutdown = sd_disconnect,
};

#include "kunit.c"
