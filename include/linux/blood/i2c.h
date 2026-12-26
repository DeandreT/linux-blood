/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_BLOOD_I2C_H
#define _LINUX_BLOOD_I2C_H

#include <linux/errno.h>
#include <linux/i2c.h>

/*
 * Sleepable, synchronous reads. The dispatcher supplies a live bound client
 * and authorizes the register. Keep results signed until errors are handled.
 */
static inline s32 bk_smbus_read_byte(const struct i2c_client *client, u8 reg)
{
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_READ_BYTE_DATA))
		return -EOPNOTSUPP;

	return i2c_smbus_read_byte_data(client, reg);
}

static inline s32 bk_smbus_read_word(const struct i2c_client *client, u8 reg)
{
	if (!i2c_check_functionality(client->adapter, I2C_FUNC_SMBUS_READ_WORD_DATA))
		return -EOPNOTSUPP;

	return i2c_smbus_read_word_data(client, reg);
}

/* One 8-bit register address, repeated START, then two big-endian bytes. */
static inline s32 bk_i2c_read_be16(const struct i2c_client *client, u8 reg)
{
	u8 data[2];
	struct i2c_msg msgs[] = {
		{ .addr = client->addr, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD,
		  .len = sizeof(data), .buf = data },
	};
	int ret;

	if (client->addr > 0x7f ||
	    client->flags & (I2C_CLIENT_TEN | I2C_CLIENT_PEC |
			     I2C_CLIENT_SCCB | I2C_CLIENT_SLAVE) ||
	    !i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EOPNOTSUPP;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;

	return (data[0] << 8) | data[1];
}

#endif /* _LINUX_BLOOD_I2C_H */
