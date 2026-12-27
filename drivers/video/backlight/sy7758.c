// SPDX-License-Identifier: GPL-2.0-only
/*
 * Silergy SY7758 and SG Micro SGM37604A backlight driver
 *
 * Copyright (C) 2026 The LineageOS Project
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regmap.h>

#define SY7758_MAX_BRIGHTNESS		0xfff
#define SY7758_MIN_BRIGHTNESS		15
#define SY7758_REG_ID			0x03
#define SY7758_ID			0x63
#define SY7758_REG_LEVEL_LOW		0x10
#define SY7758_REG_LEVEL_HIGH		0x11

#define SGM37604A_ADDR			0x36
#define SGM37604A_REG_LEVEL_LOW		0x1a
#define SGM37604A_REG_LEVEL_HIGH	0x19

struct sy7758 {
	struct i2c_client *client;
	struct regmap *regmap;
	struct list_head node;
	bool is_sgm;
	bool enabled;
};

/* The panel is lit by several chips which always share one level */
static LIST_HEAD(sy7758_chips);
static DEFINE_MUTEX(sy7758_lock);
static struct backlight_device *sy7758_bd;
static unsigned int sy7758_level;

static const struct regmap_config sy7758_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
};

static int sy7758_write_level(struct sy7758 *chip, unsigned int level)
{
	int rc;

	if (chip->is_sgm) {
		rc = regmap_write(chip->regmap, SGM37604A_REG_LEVEL_LOW, level & 0xf);
		if (rc)
			return rc;
		return regmap_write(chip->regmap, SGM37604A_REG_LEVEL_HIGH, level >> 4);
	}

	rc = regmap_write(chip->regmap, SY7758_REG_LEVEL_LOW, level & 0xff);
	if (rc)
		return rc;
	return regmap_write(chip->regmap, SY7758_REG_LEVEL_HIGH, level >> 8);
}

static int sy7758_enable(struct sy7758 *chip, unsigned int level)
{
	const struct reg_sequence sgm_seq[] = {
		{ 0x11, 0x65 },
		{ 0x1b, 0x01 },
	};
	const struct reg_sequence sy_seq[] = {
		{ 0x01, 0x83 },
		{ 0xa2, 0x20 },
		{ 0xa1, 0xef },
		{ 0x16, 0x0f },
		{ SY7758_REG_LEVEL_LOW, level & 0xff },
		{ SY7758_REG_LEVEL_HIGH, level >> 8 },
		{ 0xa4, 0x02 },
		{ 0xa2, 0x28 },
	};

	if (chip->is_sgm)
		return regmap_multi_reg_write(chip->regmap, sgm_seq, ARRAY_SIZE(sgm_seq));
	return regmap_multi_reg_write(chip->regmap, sy_seq, ARRAY_SIZE(sy_seq));
}

static int sy7758_set_chip(struct sy7758 *chip, unsigned int level)
{
	int rc;

	if (level && !chip->enabled) {
		rc = sy7758_enable(chip, level);
		if (rc)
			return rc;
		chip->enabled = true;
	}

	rc = sy7758_write_level(chip, level);
	if (!level)
		chip->enabled = false;

	return rc;
}

static int sy7758_update_status(struct backlight_device *bd)
{
	unsigned int level = backlight_get_brightness(bd);
	struct sy7758 *chip;
	int rc = 0, ret;

	if (level)
		level = max_t(unsigned int, level, SY7758_MIN_BRIGHTNESS);

	mutex_lock(&sy7758_lock);
	if (level == sy7758_level)
		goto unlock;

	list_for_each_entry(chip, &sy7758_chips, node) {
		ret = sy7758_set_chip(chip, level);
		if (ret) {
			dev_err(&chip->client->dev, "failed to set level %u: %d\n", level, ret);
			rc = ret;
		}
	}
	sy7758_level = level;

	if (!level)
		usleep_range(10000, 11000);
unlock:
	mutex_unlock(&sy7758_lock);

	return rc;
}

static const struct backlight_ops sy7758_ops = {
	.update_status = sy7758_update_status,
};

static int sy7758_probe(struct i2c_client *client)
{
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = SY7758_MAX_BRIGHTNESS,
	};
	struct backlight_device *bd;
	struct sy7758 *chip;
	unsigned int id;
	int rc;

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	chip->client = client;
	chip->regmap = devm_regmap_init_i2c(client, &sy7758_regmap_config);
	if (IS_ERR(chip->regmap))
		return PTR_ERR(chip->regmap);

	/* Boards use either chip, only the SY7758 answers at the probed address */
	rc = regmap_read(chip->regmap, SY7758_REG_ID, &id);
	if (rc || id != SY7758_ID) {
		chip->is_sgm = true;
		client->addr = SGM37604A_ADDR;
	}

	mutex_lock(&sy7758_lock);
	if (!sy7758_bd) {
		bd = backlight_device_register("sy7758", &client->dev, NULL, &sy7758_ops, &props);
		if (IS_ERR(bd)) {
			mutex_unlock(&sy7758_lock);
			return PTR_ERR(bd);
		}
		sy7758_bd = bd;
	}
	list_add_tail(&chip->node, &sy7758_chips);
	if (sy7758_level)
		sy7758_set_chip(chip, sy7758_level);
	mutex_unlock(&sy7758_lock);

	i2c_set_clientdata(client, chip);
	dev_info(&client->dev, "found %s\n", chip->is_sgm ? "SGM37604A" : "SY7758");

	return 0;
}

static void sy7758_remove(struct i2c_client *client)
{
	struct sy7758 *chip = i2c_get_clientdata(client);
	struct backlight_device *bd = NULL;

	mutex_lock(&sy7758_lock);
	list_del(&chip->node);
	if (list_empty(&sy7758_chips)) {
		bd = sy7758_bd;
		sy7758_bd = NULL;
		sy7758_level = 0;
	}
	mutex_unlock(&sy7758_lock);

	/* Unregistering updates the status, which takes the lock */
	if (bd)
		backlight_device_unregister(bd);
}

static const struct of_device_id sy7758_of_match[] = {
	{ .compatible = "sy,sy7758" },
	{ }
};
MODULE_DEVICE_TABLE(of, sy7758_of_match);

static const struct i2c_device_id sy7758_id[] = {
	{ "sy7758" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, sy7758_id);

static struct i2c_driver sy7758_driver = {
	.driver = {
		.name = "sy7758",
		.of_match_table = sy7758_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = sy7758_probe,
	.remove = sy7758_remove,
	.id_table = sy7758_id,
};
module_i2c_driver(sy7758_driver);

MODULE_DESCRIPTION("Silergy SY7758 backlight driver");
MODULE_LICENSE("GPL");
