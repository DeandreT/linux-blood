/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_SPI_H
#define _LINUX_BLOOD_SPI_H

#include <linux/blood/abi.h>
#include <linux/limits.h>
#include <linux/spi/spi.h>

/* The driver supplies the allowed command and continuation for this edge. */
static inline int bk_spi_read_be16(struct spi_device *spi, const struct bk_request *req,
				   u8 command, u8 resume)
{
	ssize_t ret;

	if (!bk_match(req, BK_OP_SPI_READ_BE16, BK_ROLE_SPI, resume, command))
		return -EPROTO;
	ret = spi_w8r16be(spi, command);
	if (ret < -MAX_ERRNO || ret > U16_MAX)
		return -EPROTO;
	return ret;
}

#endif /* _LINUX_BLOOD_SPI_H */
