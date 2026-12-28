/*
 * Copyright (C) 2010 - 2022 Novatek, Inc.
 *
 * $Revision: 126056 $
 * $Date: 2023-09-20 17:39:05 +0800 $
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/gpio.h>
#include <linux/proc_fs.h>
#include <linux/input/mt.h>
#include <linux/of_gpio.h>
#include <linux/of_irq.h>
#include "nt36xxx.h"
#include <uapi/linux/sched/types.h>

#include <linux/soc/qcom/panel_event_notifier.h>

#include <linux/jiffies.h>

static struct delayed_work nvt_esd_check_work;
static struct workqueue_struct *nvt_esd_check_wq;
static unsigned long irq_timer = 0;
uint8_t esd_check = false;
uint8_t esd_retry = 0;

struct nvt_ts_data *ts;

static struct workqueue_struct *nvt_fwu_wq;
extern void Boot_Update_Firmware(struct work_struct *work);

static struct drm_panel *active_panel;
static void *notifier_cookie;
static void nvt_panel_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *event, void *client_data);

static int32_t nvt_ts_resume(struct device *dev);

#define TOUCH_MAJOR_MAX_VALUE 255
static int nvt_pen_update_status(bool force);
static int nvt_set_screen_angle(void);

uint32_t ENG_RST_ADDR  = 0x7FFF80;
uint32_t SPI_RD_FAST_ADDR = 0;	//read from dtsi

static uint8_t bTouchIsAwake = 0;

/*MIPP Start*/
void nvt_pen_data_collect(struct nvt_pen_press* press)
{
	struct nvt_pen_pdata* pdata = NULL;
	struct nvt_pen_press_buff* press_buff = NULL;

	if(IS_ERR_OR_NULL(ts->pen_pdata)) {
        NVT_ERR("MIPP padta has not been registered\n");
        return;
    }
	pdata = ts->pen_pdata;

	spin_lock(&pdata->spinlock);
	press_buff = pdata->buff;
	memcpy(&press_buff->buff[press_buff->head], press, sizeof(struct nvt_pen_press));
	press_buff->head++;
	press_buff->head &= MIPP_MAX_BUFFER_LENGTH - 1;
	spin_unlock(&pdata->spinlock);
}

unsigned int nvt_pen_press_get(void)
{
	int read_pos;
	unsigned int pressure;
	struct nvt_pen_pdata* pdata = NULL;
	struct nvt_pen_press_buff* press_buff = NULL;

	/*attention*/
	if(IS_ERR_OR_NULL(ts->pen_pdata)) {
        NVT_ERR("MIPP pdata has not been registered\n");
        return 0;
    }
	pdata = ts->pen_pdata;

	spin_lock(&pdata->spinlock);
	press_buff = pdata->buff;
	if(press_buff->head) {
		read_pos = press_buff->head - 1;
	} else {
		read_pos = MIPP_MAX_BUFFER_LENGTH - 1;
	}
	pressure = press_buff->buff[read_pos].pressure;
	spin_unlock(&pdata->spinlock);

	return pressure;
}

long long nvt_time_stamp_transfer(char* data, int len)
{
	int i = 0;
	long long time = 0;

	len = (len > 8) ? 8 : len;

	for(i = 0; i < (len / 2); i++) {
		time |= data[i * 2 + 1];
		time <<= 8;
		time |= data[i * 2];
		if(i < (len / 2 - 1)) {
			time <<= 8;
		}
	}

	//NVT_LOG("%lld\n", time);
	return time;
}

static ssize_t nvt_pen_fops_write(struct file *file, const char __user *user, size_t size, loff_t *loff)
{
	int copy = 0;
	struct nvt_pen_press press;
	char data[MIPP_PEN_DATA_LENGTH] = {0};

	copy = min(size, (size_t)MIPP_PEN_DATA_LENGTH);
	if(copy_from_user(data, user, copy)){
		return -EFAULT;
	}

	if(data[0] != 0x05) {
		goto err_data_format;
	}
	press.time_stamp = \
		nvt_time_stamp_transfer(&data[MIPP_PEN_TIME_OFFSET], MIPP_PEN_TIME_LENGTH);
	press.pressure = ((unsigned int)data[2] << 8) | data[1];
    //pressure collect
	nvt_pen_data_collect(&press);

err_data_format:
	return 0;
}

static void nvt_pen_send_id(uint8_t pen_id, uint8_t pen_hopping_frequency)
{
	int cmd = 0;
	char* mesg[2];
	char cmd_str[MIPP_MAX_UEVENT_LENGTH];
	struct nvt_pen_pdata* pdata = NULL;
    struct nvt_pen_device* device = NULL;

	if(IS_ERR_OR_NULL(ts->pen_pdata)) {
        NVT_ERR("MIPP padta has not been registered\n");
        return;
    }
	pdata = ts->pen_pdata;

	cmd = ((int)MIPP_PEN_FREQUENCY << 16) | ((pen_id & 0xFF) << 8) | (pen_hopping_frequency & 0xFF);
	if(snprintf(cmd_str, sizeof(cmd_str), "MIPP_PEN_STATE=%d", cmd) < 0) {
		NVT_ERR("MIPP failed to copy cmd\n");
		return;
	}

	mesg[0] = cmd_str;
	mesg[1] = NULL;

    device = pdata->dev;
	kobject_uevent_env(&device->dev->kobj, KOBJ_CHANGE, mesg);
	NVT_LOG("MIPP send pen hopping cmd: %x\n", cmd);
}

static const struct file_operations nvt_pen_fops = {
	.owner = THIS_MODULE,
	.write = nvt_pen_fops_write,
};

static int nvt_pen_device_register(struct nvt_ts_data* nvt_data)
{
	int ret = 0;
    struct device* dev = &nvt_data->client->dev;
    struct nvt_pen_pdata* pdata = NULL;
    struct nvt_pen_device* device = NULL;

	pdata = devm_kzalloc(dev, sizeof(struct nvt_pen_pdata), GFP_KERNEL);
	if (pdata == NULL) {
		NVT_ERR("MIPP failed to allocated pdata\n");
		ret = -1;
		goto err_malloc_pdata;
	}

    spin_lock_init(&pdata->spinlock);

	pdata->dev = devm_kzalloc(dev, sizeof(struct nvt_pen_device), GFP_KERNEL);
	if(pdata->dev == NULL) {
		NVT_ERR("MIPP failed to allocated device\n");
		ret = -1;
		goto err_malloc_dev;
	}

    pdata->buff = devm_kzalloc(dev, sizeof(struct nvt_pen_press_buff), GFP_KERNEL);
	if(pdata->buff == NULL) {
		NVT_ERR("MIPP failed to allocated buffer\n");
		ret = -1;
		goto err_malloc_buff;
	}

    device = pdata->dev;
	device->dev = NULL;
	device->class.name  = "mipp_pen";

	ret = class_register(&device->class);
	if(ret < 0) {
		NVT_LOG("MIPP class register fail\n");
		goto err_register_class;
	}

	if(alloc_chrdev_region(&device->basedev, 0, 1, "mipp_pen") < 0) {
		NVT_LOG("MIPP alloc region fail\n");
		ret = -1;
		goto err_alloc_region;
	}

	cdev_init(&device->cdev, &nvt_pen_fops);
	if(cdev_add(&device->cdev, (device->basedev + 0), 1)) {
		NVT_LOG("MIPP add character device fail\n");
		ret = -1;
		goto err_add_cdev;
	}

	device->dev = device_create(&device->class, NULL, device->basedev + 0, NULL, "mipp_pen0");
	if(IS_ERR_OR_NULL(device->dev)) {
		NVT_LOG("MIPP create device fail\n");
		ret = -1;
		goto err_device_create;
	}

    nvt_data->pen_pdata = pdata;
	NVT_LOG("MIPP pen device register success\n");
	return 0;

err_device_create:
	cdev_del(&device->cdev);
err_add_cdev:
	unregister_chrdev_region(device->basedev, 1);
err_alloc_region:
	class_unregister(&device->class);
err_register_class:
    device = NULL;
err_malloc_buff:
	if(pdata->buff) {
		devm_kfree(dev, pdata->buff);
		pdata->buff = NULL;
	}
err_malloc_dev:
    if(pdata->dev) {
        devm_kfree(dev, pdata->dev);
        pdata->dev = NULL;
    }
err_malloc_pdata:
	if(pdata) {
		devm_kfree(dev, pdata);
		pdata = NULL;
	}
	return ret;
}

static void nvt_pen_device_release(struct nvt_ts_data* nvt_data)
{
    struct device* dev = &nvt_data->client->dev;
	struct nvt_pen_pdata* pdata = NULL;
    struct nvt_pen_device* device = NULL;

	pdata = nvt_data->pen_pdata;
    device = nvt_data->pen_pdata->dev;
	device_destroy(&device->class, device->basedev + 0);
	cdev_del(&device->cdev);
	unregister_chrdev_region(device->basedev, 1);
	class_unregister(&device->class);
    if(pdata->buff) {
        devm_kfree(dev, pdata->buff);
        pdata->buff = NULL;
    }

    device = NULL;
    if(pdata->dev) {
        devm_kfree(dev, pdata->dev);
        pdata->dev = NULL;
    }

	if(pdata) {
		devm_kfree(dev, pdata);
		pdata = NULL;
	}
	NVT_LOG("MIPP device release success\n");
}
/*MIPP End*/

static void nvt_ts_usb_plugin_handler(int usbFlag)
{
	uint8_t buf[8] = {0};
	int32_t ret = 0;
	if ( !bTouchIsAwake ) {
		NVT_ERR("TP is suspend\n");
		return;
	}
	mutex_lock(&ts->lock);
	msleep(35);
	//---set xdata index to EVENT BUF ADDR---
	ret = nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);
	if (ret < 0) {
		NVT_ERR("Set event buffer index fail!\n");
		goto exit;
	}
	buf[0] = EVENT_MAP_HOST_CMD;
	if (usbFlag) {
        NVT_LOG("usb insert\n");
		buf[1] = 0x53;// power plug ac on
	}
	else {
        NVT_LOG("usb pull out\n");
		buf[1] = 0x51;// power plug off
	}
	ret = CTP_SPI_WRITE(ts->client, buf, 2);
	if (ret < 0) {
		NVT_ERR("Write pwr plug switch command fail!\n");
		goto exit;
	}
exit:
	mutex_unlock(&ts->lock);
}

static int last_usb_online = -1;
static int current_usb_online = 0;

static void nvt_usb_online_work(struct work_struct *work)
{
	int ret;
	struct power_supply *usb_psy;
	union power_supply_propval pval = {0, };

	usb_psy = power_supply_get_by_name("usb");
	if (!usb_psy) {
		pr_err("get usb psy failed\n");
		return;
	}

	ret = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_ONLINE, &pval);
	power_supply_put(usb_psy);
	if (ret) {
		pr_err("get usb psy online state failed\n");
		return;
	}
    //NVT_LOG("last_usb_online=%d, pval.intval=%d\n", last_usb_online, pval.intval);

	if (pval.intval != last_usb_online){
        current_usb_online = pval.intval;
		NVT_LOG("usb_online state has changed, current_online(%d), last_online(%d) \n", pval.intval, last_usb_online);
		nvt_ts_usb_plugin_handler(pval.intval);
		last_usb_online = pval.intval;
	}
}

static int nvt_power_usb_notifier_callback(struct notifier_block *nb, unsigned long ev, void *v)
{
    struct nvt_ts_data *ts = container_of(nb, struct nvt_ts_data, power_usb_notifier);

    if (ev != PSY_EVENT_PROP_CHANGED)
        return -1;

    flush_workqueue(ts->event_wq);
    queue_work(ts->event_wq, &ts->online_work);

    return 0;
}

/*******************************************************
Description:
	Novatek touchscreen irq enable/disable function.

return:
	n.a.
*******************************************************/
static void nvt_irq_enable(bool enable)
{
	if (enable) {
		if (!ts->irq_enabled) {
			enable_irq(ts->client->irq);
			ts->irq_enabled = true;
		}
	} else {
		if (ts->irq_enabled) {
			disable_irq(ts->client->irq);
			ts->irq_enabled = false;
		}
	}
}

/*******************************************************
Description:
	Novatek touchscreen spi read/write core function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static inline int32_t spi_read_write(struct spi_device *client, uint8_t *buf, size_t len , NVT_SPI_RW rw)
{
	struct spi_message m;
	struct spi_transfer t = {
		.len    = len,
	};

	memset(ts->xbuf, 0, len + DUMMY_BYTES);
	memcpy(ts->xbuf, buf, len);

	switch (rw) {
		case NVTREAD:
			t.tx_buf = ts->xbuf;
			t.rx_buf = ts->rbuf;
			t.len    = (len + DUMMY_BYTES);
			break;

		case NVTWRITE:
			t.tx_buf = ts->xbuf;
			break;
	}

	spi_message_init(&m);
	spi_message_add_tail(&t, &m);
	return spi_sync(client, &m);
}

/*******************************************************
Description:
	Novatek touchscreen spi read function.

return:
	Executive outcomes. 2---succeed. -5---I/O error
*******************************************************/
int32_t CTP_SPI_READ(struct spi_device *client, uint8_t *buf, uint16_t len)
{
	int32_t ret = -1;
	int32_t retries = 0;

	mutex_lock(&ts->xbuf_lock);

	buf[0] = SPI_READ_MASK(buf[0]);

	while (retries < 5) {
		ret = spi_read_write(client, buf, len, NVTREAD);
		if (ret == 0) break;
		retries++;
	}

	if (unlikely(retries == 5)) {
		NVT_ERR("read error, ret=%d\n", ret);
		ret = -EIO;
	} else {
		memcpy((buf+1), (ts->rbuf+2), (len-1));
	}

	mutex_unlock(&ts->xbuf_lock);

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen spi write function.

return:
	Executive outcomes. 1---succeed. -5---I/O error
*******************************************************/
int32_t CTP_SPI_WRITE(struct spi_device *client, uint8_t *buf, uint16_t len)
{
	int32_t ret = -1;
	int32_t retries = 0;

	mutex_lock(&ts->xbuf_lock);

	buf[0] = SPI_WRITE_MASK(buf[0]);

	while (retries < 5) {
		ret = spi_read_write(client, buf, len, NVTWRITE);
		if (ret == 0)	break;
		retries++;
	}

	if (unlikely(retries == 5)) {
		NVT_ERR("error, ret=%d\n", ret);
		ret = -EIO;
	}

	mutex_unlock(&ts->xbuf_lock);

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen set index/page/addr address.

return:
	Executive outcomes. 0---succeed. -5---access fail.
*******************************************************/
int32_t nvt_set_page(uint32_t addr)
{
	uint8_t buf[4] = {0};

	buf[0] = 0xFF;	//set index/page/addr command
	buf[1] = (addr >> 15) & 0xFF;
	buf[2] = (addr >> 7) & 0xFF;

	return CTP_SPI_WRITE(ts->client, buf, 3);
}

/*******************************************************
Description:
	Novatek touchscreen write data to specify address.

return:
	Executive outcomes. 0---succeed. -5---access fail.
*******************************************************/
int32_t nvt_write_addr(uint32_t addr, uint8_t data)
{
	int32_t ret = 0;
	uint8_t buf[4] = {0};

	//---set xdata index---
	buf[0] = 0xFF;	//set index/page/addr command
	buf[1] = (addr >> 15) & 0xFF;
	buf[2] = (addr >> 7) & 0xFF;
	ret = CTP_SPI_WRITE(ts->client, buf, 3);
	if (ret) {
		NVT_ERR("set page 0x%06X failed, ret = %d\n", addr, ret);
		return ret;
	}

	//---write data to index---
	buf[0] = addr & (0x7F);
	buf[1] = data;
	ret = CTP_SPI_WRITE(ts->client, buf, 2);
	if (ret) {
		NVT_ERR("write data to 0x%06X failed, ret = %d\n", addr, ret);
		return ret;
	}

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen read value to specific register.

return:
	Executive outcomes. 0---succeed. -5---access fail.
*******************************************************/
int32_t nvt_read_reg(nvt_ts_reg_t reg, uint8_t *val)
{
	int32_t ret = 0;
	uint32_t addr = 0;
	uint8_t mask = 0;
	uint8_t shift = 0;
	uint8_t buf[8] = {0};
	uint8_t temp = 0;

	addr = reg.addr;
	mask = reg.mask;
	/* get shift */
	temp = reg.mask;
	shift = 0;
	while (1) {
		if ((temp >> shift) & 0x01)
			break;
		if (shift == 8) {
			NVT_ERR("mask all bits zero!\n");
			ret = -1;
			break;
		}
		shift++;
	}
	/* read the byte of the register is in */
	nvt_set_page(addr);
	buf[0] = addr & 0xFF;
	buf[1] = 0x00;
	ret = CTP_SPI_READ(ts->client, buf, 2);
	if (ret < 0) {
		NVT_ERR("CTP_SPI_READ failed!(%d)\n", ret);
		goto nvt_read_register_exit;
	}
	/* get register's value in its field of the byte */
	*val = (buf[1] & mask) >> shift;

nvt_read_register_exit:
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen clear status & enable fw crc function.

return:
	N/A.
*******************************************************/
void nvt_fw_crc_enable(void)
{
	uint8_t buf[8] = {0};

	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(ts->mmap->EVENT_BUF_ADDR);

	//---clear fw reset status---
	buf[0] = EVENT_MAP_RESET_COMPLETE & (0x7F);
	buf[1] = 0x00;
	buf[2] = 0x00;
	buf[3] = 0x00;
	buf[4] = 0x00;
	buf[5] = 0x00;
	buf[6] = 0x00;
	CTP_SPI_WRITE(ts->client, buf, 7);

	//---enable fw crc---
	buf[0] = EVENT_MAP_HOST_CMD & (0x7F);
	buf[1] = 0xAE;	//enable fw crc command
	buf[2] = 0x00;
	CTP_SPI_WRITE(ts->client, buf, 3);
}

/*******************************************************
Description:
	Novatek touchscreen set boot ready function.

return:
	N/A.
*******************************************************/
void nvt_boot_ready(void)
{
	//---write BOOT_RDY status cmds---
	nvt_write_addr(ts->mmap->BOOT_RDY_ADDR, 1);

	mdelay(5);

	if (ts->hw_crc == HWCRC_NOSUPPORT) {
		//---write BOOT_RDY status cmds---
		nvt_write_addr(ts->mmap->BOOT_RDY_ADDR, 0);

		//---write POR_CD cmds---
		nvt_write_addr(ts->mmap->POR_CD_ADDR, 0xA0);
	}
}

/*******************************************************
Description:
	Novatek touchscreen enable auto copy mode function.

return:
	N/A.
*******************************************************/
void nvt_tx_auto_copy_mode(void)
{
	if (ts->auto_copy == CHECK_SPI_DMA_TX_INFO) {
		//---write TX_AUTO_COPY_EN cmds---
		nvt_write_addr(ts->mmap->TX_AUTO_COPY_EN, 0x69);
	} else if (ts->auto_copy == CHECK_TX_AUTO_COPY_EN) {
		//---write SPI_MST_AUTO_COPY cmds---
		nvt_write_addr(ts->mmap->TX_AUTO_COPY_EN, 0x56);
	}

	NVT_ERR("tx auto copy mode %d enable\n", ts->auto_copy);
}

/*******************************************************
Description:
	Novatek touchscreen check spi dma tx info function.

return:
	Executive outcomes. 0---succeed. -1---fail.
*******************************************************/
int32_t nvt_check_spi_dma_tx_info(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 200;

	if (ts->mmap->SPI_DMA_TX_INFO == 0) {
		NVT_ERR("error, SPI_DMA_TX_INFO = 0\n");
		return -1;
	}

	for (i = 0; i < retry; i++) {
		//---set xdata index to SPI_DMA_TX_INFO---
		nvt_set_page(ts->mmap->SPI_DMA_TX_INFO);

		//---read spi dma status---
		buf[0] = ts->mmap->SPI_DMA_TX_INFO & 0x7F;
		buf[1] = 0xFF;
		CTP_SPI_READ(ts->client, buf, 2);

		if (buf[1] == 0x00)
			break;

		usleep_range(1000, 1000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen check tx auto copy state function.

return:
	Executive outcomes. 0---succeed. -1---fail.
*******************************************************/
int32_t nvt_check_tx_auto_copy(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 200;

	if (ts->mmap->TX_AUTO_COPY_EN == 0) {
		NVT_ERR("error, TX_AUTO_COPY_EN = 0\n");
		return -1;
	}

	for (i = 0; i < retry; i++) {
		//---set xdata index to SPI_MST_AUTO_COPY---
		nvt_set_page(ts->mmap->TX_AUTO_COPY_EN);

		//---read auto copy status---
		buf[0] = ts->mmap->TX_AUTO_COPY_EN & 0x7F;
		buf[1] = 0xFF;
		CTP_SPI_READ(ts->client, buf, 2);

		if (buf[1] == 0x00)
			break;

		usleep_range(1000, 1000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen wait auto copy finished function.

return:
	Executive outcomes. 0---succeed. -1---fail.
*******************************************************/
int32_t nvt_wait_auto_copy(void)
{
	if (ts->auto_copy == CHECK_SPI_DMA_TX_INFO) {
		return nvt_check_spi_dma_tx_info();
	} else if (ts->auto_copy == CHECK_TX_AUTO_COPY_EN) {
		return nvt_check_tx_auto_copy();
	} else {
		NVT_ERR("failed, not support mode %d!\n", ts->auto_copy);
		return -1;
	}
}

/*******************************************************
Description:
	Novatek touchscreen eng reset cmd
    function.

return:
	n.a.
*******************************************************/
void nvt_eng_reset(void)
{
	//---eng reset cmds to ENG_RST_ADDR---
	nvt_write_addr(ENG_RST_ADDR, 0x5A);

	mdelay(1);	//wait tMCU_Idle2TP_REX_Hi after TP_RST
}

/*******************************************************
Description:
	Novatek touchscreen reset MCU
    function.

return:
	n.a.
*******************************************************/
void nvt_sw_reset(void)
{
	//---software reset cmds to SWRST_SIF_ADDR---
	nvt_write_addr(ts->swrst_sif_addr, 0x55);

	msleep(10);
}

/*******************************************************
Description:
	Novatek touchscreen reset MCU then into idle mode
    function.

return:
	n.a.
*******************************************************/
void nvt_sw_reset_idle(void)
{
	//---MCU idle cmds to SWRST_SIF_ADDR---
	nvt_write_addr(ts->swrst_sif_addr, 0xAA);

	msleep(15);
}

/*******************************************************
Description:
	Novatek touchscreen reset MCU (boot) function.

return:
	n.a.
*******************************************************/
void nvt_bootloader_reset(void)
{
	//---reset cmds to SWRST_SIF_ADDR---
	nvt_write_addr(ts->swrst_sif_addr, 0x69);

	mdelay(5);	//wait tBRST2FR after Bootload RST

	if (SPI_RD_FAST_ADDR) {
		/* disable SPI_RD_FAST */
		nvt_write_addr(SPI_RD_FAST_ADDR, 0x00);
	}

	NVT_LOG("end\n");
}

/*******************************************************
Description:
	Novatek touchscreen clear FW status function.

return:
	Executive outcomes. 0---succeed. -1---fail.
*******************************************************/
int32_t nvt_clear_fw_status(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 20;

	for (i = 0; i < retry; i++) {
		//---set xdata index to EVENT BUF ADDR---
		nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE);

		//---clear fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0x00;
		CTP_SPI_WRITE(ts->client, buf, 2);

		//---read fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0xFF;
		CTP_SPI_READ(ts->client, buf, 2);

		if (buf[1] == 0x00)
			break;

		usleep_range(10000, 10000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen check FW status function.

return:
	Executive outcomes. 0---succeed. -1---failed.
*******************************************************/
int32_t nvt_check_fw_status(void)
{
	uint8_t buf[8] = {0};
	int32_t i = 0;
	const int32_t retry = 100;

	usleep_range(20000, 20000);

	for (i = 0; i < retry; i++) {
		//---set xdata index to EVENT BUF ADDR---
		nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE);

		//---read fw status---
		buf[0] = EVENT_MAP_HANDSHAKING_or_SUB_CMD_BYTE;
		buf[1] = 0x00;
		CTP_SPI_READ(ts->client, buf, 2);

		if ((buf[1] & 0xF0) == 0xA0)
			break;

		usleep_range(10000, 10000);
	}

	if (i >= retry) {
		NVT_ERR("failed, i=%d, buf[1]=0x%02X\n", i, buf[1]);
		return -1;
	} else {
		return 0;
	}
}

/*******************************************************
Description:
	Novatek touchscreen check FW reset state function.

return:
	Executive outcomes. 0---succeed. -1---failed.
*******************************************************/
int32_t nvt_check_fw_reset_state(RST_COMPLETE_STATE check_reset_state)
{
	uint8_t buf[8] = {0};
	int32_t ret = 0;
	int32_t retry = 0;
	int32_t retry_max = (check_reset_state == RESET_STATE_INIT) ? 10 : 50;

	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_RESET_COMPLETE);

	while (1) {
		//---read reset state---
		buf[0] = EVENT_MAP_RESET_COMPLETE;
		buf[1] = 0x00;
		CTP_SPI_READ(ts->client, buf, 6);

		if ((buf[1] >= check_reset_state) && (buf[1] <= RESET_STATE_MAX)) {
			ret = 0;
			break;
		}

		retry++;
		if(unlikely(retry > retry_max)) {
			NVT_ERR("error, retry=%d, buf[1]=0x%02X, 0x%02X, 0x%02X, 0x%02X, 0x%02X\n",
				retry, buf[1], buf[2], buf[3], buf[4], buf[5]);
			ret = -1;
			break;
		}

		usleep_range(10000, 10000);
	}

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen get firmware related information
	function.

return:
	Executive outcomes. 0---success. -1---fail.
*******************************************************/
int32_t nvt_get_fw_info(void)
{
	uint8_t buf[64] = {0};
	uint32_t retry_count = 0;
	int32_t ret = 0;

info_retry:
	//---set xdata index to EVENT BUF ADDR---
	nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_FWINFO);

	//---read fw info---
	buf[0] = EVENT_MAP_FWINFO;
	CTP_SPI_READ(ts->client, buf, 39);
	if ((buf[1] + buf[2]) != 0xFF) {
		NVT_ERR("FW info is broken! fw_ver=0x%02X, ~fw_ver=0x%02X\n", buf[1], buf[2]);
		if (retry_count < 3) {
			retry_count++;
			NVT_ERR("retry_count=%d\n", retry_count);
			goto info_retry;
		} else {
			ts->fw_ver = 0;
			ts->max_button_num = TOUCH_KEY_NUM;
			NVT_ERR("Set default fw_ver=%d, max_button_num=%d!\n",
					ts->fw_ver, ts->max_button_num);
			ret = -1;
			goto out;
		}
	}
	ts->fw_ver = buf[1];
	ts->x_num = buf[3];
	ts->y_num = buf[4];
	ts->max_button_num = buf[11];
	ts->nvt_pid = (uint16_t)((buf[36] << 8) | buf[35]);
	if (ts->pen_support) {
		ts->x_gang_num = buf[37];
		ts->y_gang_num = buf[38];
	}
	NVT_LOG("fw_ver=0x%02X, fw_type=0x%02X, PID=0x%04X\n", ts->fw_ver, buf[14], ts->nvt_pid);

	ret = 0;
out:

	return ret;
}

/*******************************************************
  Create Device Node (Proc Entry)
*******************************************************/

#define GESTURE_DOUBLE_CLICK    15
/* customized gesture id */
#define DATA_PROTOCOL           30

/* function page definition */
#define FUNCPAGE_GESTURE         1

/*******************************************************
Description:
	Novatek touchscreen wake up gesture report function.

return:
	n.a.
*******************************************************/
static void nvt_ts_wakeup_gesture_report(uint8_t gesture_id, uint8_t *data)
{
	/* support fw special data protocol */
	if (gesture_id == DATA_PROTOCOL && data[2] == FUNCPAGE_GESTURE)
		gesture_id = data[3];

	NVT_LOG("gesture_id = %d\n", gesture_id);

	if (gesture_id == GESTURE_DOUBLE_CLICK && ts->is_gesture_mode)
		notify_oneshot_sensor(ONESHOT_SENSOR_DOUBLE_TAP, 1);
}

/*******************************************************
Description:
	Novatek touchscreen parse device tree function.

return:
	n.a.
*******************************************************/
static int32_t nvt_parse_dt(struct device *dev)
{
	struct device_node *np = dev->of_node;
	int32_t ret = 0;

	ts->irq_gpio = of_get_named_gpio(np, "novatek,irq-gpio", 0);
	NVT_LOG("novatek,irq-gpio=%d\n", ts->irq_gpio);

	ts->pen_support = of_property_read_bool(np, "novatek,pen-support");
	NVT_LOG("novatek,pen-support=%d\n", ts->pen_support);

	ret = of_property_read_u32(np, "novatek,spi-rd-fast-addr", &SPI_RD_FAST_ADDR);
	if (ret) {
		NVT_LOG("not support novatek,spi-rd-fast-addr\n");
		SPI_RD_FAST_ADDR = 0;
		ret = 0;
	} else {
		NVT_LOG("SPI_RD_FAST_ADDR=0x%06X\n", SPI_RD_FAST_ADDR);
	}

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen config and request gpio

return:
	Executive outcomes. 0---succeed. not 0---failed.
*******************************************************/
static int nvt_gpio_config(struct nvt_ts_data *ts)
{
	int32_t ret = 0;

	/* request INT-pin (Input) */
	if (gpio_is_valid(ts->irq_gpio)) {
		ret = gpio_request_one(ts->irq_gpio, GPIOF_IN, "NVT-int");
		if (ret) {
			NVT_ERR("Failed to request NVT-int GPIO\n");
			goto err_request_irq_gpio;
		}
	}

	return ret;

err_request_irq_gpio:
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen deconfig gpio

return:
	n.a.
*******************************************************/
static void nvt_gpio_deconfig(struct nvt_ts_data *ts)
{
	if (gpio_is_valid(ts->irq_gpio))
		gpio_free(ts->irq_gpio);
}

static uint8_t nvt_fw_recovery(uint8_t *point_data)
{
	uint8_t i = 0;
	uint8_t detected = true;

	/* check pattern */
	for (i=1 ; i<7 ; i++) {
		if (point_data[i] != 0x77) {
			detected = false;
			break;
		}
	}

	return detected;
}

void nvt_esd_check_enable(uint8_t enable)
{
	/* update interrupt timer */
	irq_timer = jiffies;
	/* clear esd_retry counter, if protect function is enabled */
	esd_retry = enable ? 0 : esd_retry;
	/* enable/disable esd check flag */
	esd_check = enable;
}

static void nvt_esd_check_func(struct work_struct *work)
{
	unsigned int timer = jiffies_to_msecs(jiffies - irq_timer);

	//NVT_LOG("esd_check = %d (retry %d)\n", esd_check, esd_retry);	//DEBUG

	if ((timer > NVT_TOUCH_ESD_CHECK_PERIOD) && esd_check) {
		mutex_lock(&ts->lock);
		NVT_ERR("do ESD recovery, timer = %d, retry = %d\n", timer, esd_retry);
		/* do esd recovery, reload fw */
		nvt_update_firmware(nvt_tp_fw_name);
		mutex_unlock(&ts->lock);
		/* update interrupt timer */
		irq_timer = jiffies;
		/* update esd_retry counter */
		esd_retry++;
	}

	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));
}

#define PEN_DATA_LEN 14

static uint8_t recovery_cnt = 0;
static uint8_t nvt_wdt_fw_recovery(uint8_t *point_data)
{
   uint32_t recovery_cnt_max = 10;
   uint8_t recovery_enable = false;
   uint8_t i = 0;

   recovery_cnt++;

   /* check pattern */
   for (i=1 ; i<7 ; i++) {
       if ((point_data[i] != 0xFD) && (point_data[i] != 0xFE)) {
           recovery_cnt = 0;
           break;
       }
   }

   if (recovery_cnt > recovery_cnt_max){
       recovery_enable = true;
       recovery_cnt = 0;
   }

   return recovery_enable;
}

void nvt_clear_aci_error_flag(void)
{
	if (ts->mmap->ACI_ERR_CLR_ADDR == 0)
		return;

	nvt_write_addr(ts->mmap->ACI_ERR_CLR_ADDR, 0xA5);

	nvt_set_page(ts->mmap->EVENT_BUF_ADDR);
}

void nvt_read_fw_history(uint32_t fw_history_addr)
{
	uint8_t i = 0;
	uint8_t buf[65];
	char str[128];

	if (fw_history_addr == 0)
		return;

    nvt_set_page(fw_history_addr);

    buf[0] = (uint8_t) (fw_history_addr & 0x7F);
    CTP_SPI_READ(ts->client, buf, 64+1);	//read 64bytes history

	//print all data
	NVT_LOG("fw history 0x%X: \n", fw_history_addr);
	for (i = 0; i < 4; i++) {
		snprintf(str, sizeof(str),
				"%02X %02X %02X %02X %02X %02X %02X %02X  "
				"%02X %02X %02X %02X %02X %02X %02X %02X\n",
				buf[1+i*16], buf[2+i*16], buf[3+i*16], buf[4+i*16],
				buf[5+i*16], buf[6+i*16], buf[7+i*16], buf[8+i*16],
				buf[9+i*16], buf[10+i*16], buf[11+i*16], buf[12+i*16],
				buf[13+i*16], buf[14+i*16], buf[15+i*16], buf[16+i*16]);
		NVT_LOG("%s", str);
	}

	nvt_set_page(ts->mmap->EVENT_BUF_ADDR);
}

void nvt_read_fw_history_all(void) {

	/* ICM History */
	nvt_read_fw_history(ts->mmap->MMAP_HISTORY_EVENT0);
	nvt_read_fw_history(ts->mmap->MMAP_HISTORY_EVENT1);

	/* ICS History */
	if (ts->is_cascade) {
		nvt_read_fw_history(ts->mmap->MMAP_HISTORY_EVENT0_ICS);
		nvt_read_fw_history(ts->mmap->MMAP_HISTORY_EVENT1_ICS);
	}
}

static int32_t nvt_ts_point_data_checksum(uint8_t *buf, uint8_t length)
{
	uint8_t checksum = 0;
	int32_t i = 0;

	// Generate checksum
	for (i = 0; i < length - 1; i++) {
		checksum += buf[i + 1];
	}
	checksum = (~checksum + 1);

	// Compare ckecksum and dump fail data
	if (checksum != buf[length]) {
		NVT_ERR("i2c/spi packet checksum not match. (point_data[%d]=0x%02X, checksum=0x%02X)\n",
				length, buf[length], checksum);

		for (i = 0; i < 10; i++) {
			NVT_LOG("%02X %02X %02X %02X %02X %02X\n",
					buf[1 + i*6], buf[2 + i*6], buf[3 + i*6], buf[4 + i*6], buf[5 + i*6], buf[6 + i*6]);
		}

		NVT_LOG("%02X %02X %02X %02X %02X\n", buf[61], buf[62], buf[63], buf[64], buf[65]);

		return -1;
	}

	return 0;
}

#define FUNCPAGE_PALM 4
#define PALM_ON 1
#define PALM_OFF 2
int32_t nvt_check_palm(uint8_t input_id, uint8_t *data)
{
	int32_t ret = 0;
	uint8_t func_type = data[2];
	uint8_t palm_state = data[3];

	if ((input_id == DATA_PROTOCOL) && (func_type == FUNCPAGE_PALM)) {
		ret = palm_state;
		if (palm_state == PALM_ON) {
			NVT_LOG("get palm on event.\n");
		} else if (palm_state == PALM_OFF) {
			NVT_LOG("get palm off event.\n");
		} else {
			NVT_ERR("invalid palm state %d!\n", palm_state);
			ret = -1;
		}
	} else {
		ret = 0;
	}

	return ret;
}

#define POINT_DATA_LEN 108
/*******************************************************
Description:
	Novatek touchscreen work function.

return:
	n.a.
*******************************************************/
static irqreturn_t nvt_ts_work_func(int irq, void *data)
{
	int32_t ret = -1;
	uint8_t point_data[POINT_DATA_LEN + PEN_DATA_LEN + 1 + DUMMY_BYTES] = {0};
	uint32_t position = 0;
	uint32_t input_x = 0;
	uint32_t input_y = 0;
	uint32_t input_w = 0;
	uint32_t input_p = 0;
	uint8_t input_id = 0;
	uint8_t press_id[TOUCH_MAX_FINGER_NUM] = {0};
	int32_t i = 0;
	int32_t finger_cnt = 0;
	uint8_t pen_format_id = 0;
	uint32_t pen_x = 0;
	uint32_t pen_y = 0;
	uint32_t pen_pressure = 0;
	uint32_t pen_distance = 0;
	int8_t pen_tilt_x = 0;
	int8_t pen_tilt_y = 0;
	uint32_t pen_btn1 = 0;
	uint32_t pen_btn2 = 0;
	uint32_t pen_battery = 0;
	/*MIPP Start*/
	uint8_t pen_id = 0;
	uint8_t pen_hopping_status = 0;
	uint8_t pen_hopping_frequency = 0;
	static int32_t pen_last_distance = 1;
	struct nvt_pen_press pen_press;
	/*MIPP End*/
	static struct task_struct *touch_task = NULL;
	if (touch_task == NULL) {
		/* touch prio improve */
		touch_task = current;
		NVT_LOG("touch irq thread set to realtime\n");
		sched_set_fifo(touch_task);
	}
	cpu_latency_qos_add_request(&ts->pm_qos_req_irq, 0);

	if (bTouchIsAwake == 0) {
		pm_wakeup_event(&ts->client->dev, 5000);
	}

	mutex_lock(&ts->lock);

	if (ts->dev_pm_suspend) {
		ret = wait_for_completion_timeout(&ts->dev_pm_resume_completion, msecs_to_jiffies(500));
		if (!ret) {
			NVT_ERR("system(bus) can't finished resuming procedure, skip it!\n");
			goto XFER_ERROR;
		}
	}

	ret = CTP_SPI_READ(ts->client, point_data, POINT_DATA_LEN + 1);
	if (ret < 0) {
		NVT_ERR("CTP_SPI_READ failed.(%d)\n", ret);
		goto XFER_ERROR;
	}
/*
	//--- dump SPI buf ---
	for (i = 0; i < 10; i++) {
		printk("%02X %02X %02X %02X %02X %02X  ",
			point_data[1+i*6], point_data[2+i*6], point_data[3+i*6], point_data[4+i*6], point_data[5+i*6], point_data[6+i*6]);
	}
	printk("\n");
*/

	/* ESD protect by WDT */
	if (nvt_wdt_fw_recovery(point_data)) {
		NVT_ERR("Recover for fw reset, %02X\n", point_data[1]);
		if (point_data[1] == 0xFE) {
			nvt_sw_reset_idle();
			nvt_clear_aci_error_flag();
		}
		nvt_read_fw_history_all();
		nvt_update_firmware(nvt_tp_fw_name);
		nvt_read_fw_history_all();
		goto XFER_ERROR;
	}

	/* ESD protect by FW handshake */
	if (nvt_fw_recovery(point_data)) {
		nvt_esd_check_enable(true);
		goto XFER_ERROR;
	}

   if (POINT_DATA_LEN >= POINT_DATA_CHECKSUM_LEN) {
       ret = nvt_ts_point_data_checksum(point_data, POINT_DATA_CHECKSUM_LEN);
       if (ret) {
           goto XFER_ERROR;
       }
   }

	input_id = (uint8_t)(point_data[1] >> 3);
	if (nvt_check_palm(input_id, point_data)) {
		goto XFER_ERROR; /* to skip point data parsing */
	}

	if (bTouchIsAwake == 0) {
		input_id = (uint8_t)(point_data[1] >> 3);
		nvt_ts_wakeup_gesture_report(input_id, point_data);
		goto XFER_ERROR; /* to skip point data parsing */
	}

	finger_cnt = 0;

	for (i = 0; i < ts->max_touch_num; i++) {
		position = 1 + 6 * i;
		input_id = (uint8_t)(point_data[position + 0] >> 3);
		if ((input_id == 0) || (input_id > ts->max_touch_num))
			continue;

		if (((point_data[position] & 0x07) == 0x01) || ((point_data[position] & 0x07) == 0x02)) {	//finger down (enter & moving)
			/* update interrupt timer */
			irq_timer = jiffies;
			input_x = (uint32_t)(point_data[position + 1] << 8) + (uint32_t) (point_data[position + 2]);
			input_y = (uint32_t)(point_data[position + 3] << 8) + (uint32_t) (point_data[position + 4]);
			if ((input_x > (TOUCH_MAX_WIDTH - 1)) || (input_y > (TOUCH_MAX_HEIGHT - 1)))
				continue;
			input_w = (uint32_t)(point_data[position + 5]);
			if (input_w == 0)
				input_w = 1;
			input_p = (uint32_t)(point_data[1 + 98 + i]);
			if (input_p == 0)
				input_p = 1;

			press_id[input_id - 1] = 1;
			input_mt_slot(ts->input_dev, input_id - 1);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, true);

			input_report_abs(ts->input_dev, ABS_MT_POSITION_X, input_x);
			input_report_abs(ts->input_dev, ABS_MT_POSITION_Y, input_y);
			if( TOUCH_MAJOR_MAX_VALUE == input_w ) {
				input_w = TOUCH_MAJOR_MAX_VALUE + 1;
				NVT_LOG("palm event detected");
			}
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, input_w);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, input_p);

			finger_cnt++;
		}
	}
	for (i = 0; i < ts->max_touch_num; i++) {
		if (press_id[i] != 1) {
			input_mt_slot(ts->input_dev, i);
			input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, false);
		}
	}

	input_report_key(ts->input_dev, BTN_TOUCH, (finger_cnt > 0));

	input_sync(ts->input_dev);

	if (ts->pen_support) {
/*
		//--- dump pen buf ---
		printk("%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
			point_data[66], point_data[67], point_data[68], point_data[69], point_data[70],
			point_data[71], point_data[72], point_data[73], point_data[74], point_data[75],
			point_data[76], point_data[77], point_data[78], point_data[79]);
*/

		// parse and handle pen report
		pen_format_id = point_data[66];
		if (pen_format_id != 0xFF) {
			if (pen_format_id == 0x01) {
				/*MIPP Start*/
				// report pen data
				pen_x = (uint32_t)(point_data[67] << 8) + (uint32_t)(point_data[68]);
				pen_y = (uint32_t)(point_data[69] << 8) + (uint32_t)(point_data[70]);
				if ((pen_x > (PEN_MAX_WIDTH - 1)) || (pen_y > (PEN_MAX_HEIGHT - 1)))
					goto XFER_ERROR;
				//pen_pressure = (uint32_t)(point_data[71] << 8) + (uint32_t)(point_data[72]);
				pen_pressure = nvt_pen_press_get();
				pen_tilt_x = (int32_t)point_data[73];
				pen_tilt_y = (int32_t)point_data[74];
				pen_distance = (uint32_t)(point_data[75] << 8) + (uint32_t)(point_data[76]);
				pen_btn1 = (uint32_t)(point_data[77] & 0x01);
				pen_btn2 = (uint32_t)((point_data[77] >> 1) & 0x01);
				pen_battery = (uint32_t)point_data[78];
/*
				NVT_LOG("x=%d,y=%d,p=%d,tx=%d,ty=%d,d=%d,b1=%d,b2=%d,bat=%d\n", pen_x, pen_y, pen_pressure,
						pen_tilt_x, pen_tilt_y, pen_distance, pen_btn1, pen_btn2, pen_battery);
*/
				if(pen_distance != pen_last_distance) {
					NVT_LOG("MIPP H/I: last H/I=%d, new H/I=%d", pen_last_distance, pen_distance);
				}
				if(pen_last_distance == 1 && pen_distance == 0) {
					pen_pressure = 0x019A;
					pen_press.time_stamp = 0;
					pen_press.pressure = pen_pressure;
					nvt_pen_data_collect(&pen_press);
				}
				pen_last_distance = pen_distance;
				if(pen_distance && pen_pressure) {
					pen_pressure = 0;
				}

				input_report_abs(ts->pen_input_dev, ABS_X, pen_x);
				input_report_abs(ts->pen_input_dev, ABS_Y, pen_y);
				input_report_abs(ts->pen_input_dev, ABS_PRESSURE, pen_pressure);
				input_report_key(ts->pen_input_dev, BTN_TOUCH, !!pen_pressure);
				input_report_abs(ts->pen_input_dev, ABS_TILT_X, pen_tilt_x);
				input_report_abs(ts->pen_input_dev, ABS_TILT_Y, pen_tilt_y);
				input_report_abs(ts->pen_input_dev, ABS_DISTANCE, pen_distance);
                          	if (!!pen_distance || !!pen_pressure) {
                                  input_report_key(ts->pen_input_dev, BTN_TOOL_PEN, !!pen_distance || !!pen_pressure);
                                } else{
				// if pen_distance = 0 AND pen_pressure = 0, do not report "BTN_DIGI UP" in this situation
				}
				input_report_key(ts->pen_input_dev, BTN_STYLUS, pen_btn1);
				input_report_key(ts->pen_input_dev, BTN_STYLUS2, pen_btn2);
				/*MIPP End*/
				// TBD: pen battery event report
				// NVT_LOG("pen_battery=%d\n", pen_battery);
			} else if (pen_format_id == 0xF0) {
				// report Pen ID
			} else if (pen_format_id == 0xF1) {
				/*MIPP Start*/
				// Pen Hopping Flow Event
				pen_id = point_data[67];
				pen_hopping_frequency = point_data[68];
				pen_hopping_status = point_data[69];
				nvt_pen_send_id(pen_id, pen_hopping_frequency);
				NVT_LOG("Pen Hopping Flow Event received, pen_id=%d, pen_hopping_frequency=%d, hopping_status=%d\n",
						pen_id, pen_hopping_frequency, pen_hopping_status);
				goto XFER_ERROR;
				/*MIPP End*/
			} else {
				NVT_ERR("Unknown pen format id!\n");
				goto XFER_ERROR;
			}
		} else { // pen_format_id = 0xFF, i.e. no pen present
			input_report_abs(ts->pen_input_dev, ABS_X, 0);
			input_report_abs(ts->pen_input_dev, ABS_Y, 0);
			input_report_abs(ts->pen_input_dev, ABS_PRESSURE, 0);
			input_report_abs(ts->pen_input_dev, ABS_TILT_X, 0);
			input_report_abs(ts->pen_input_dev, ABS_TILT_Y, 0);
			input_report_abs(ts->pen_input_dev, ABS_DISTANCE, 0);
			input_report_key(ts->pen_input_dev, BTN_TOUCH, 0);
			input_report_key(ts->pen_input_dev, BTN_TOOL_PEN, 0);
			input_report_key(ts->pen_input_dev, BTN_STYLUS, 0);
			input_report_key(ts->pen_input_dev, BTN_STYLUS2, 0);
		}

		input_sync(ts->pen_input_dev);
	} /* if (ts->pen_support) */

XFER_ERROR:

	mutex_unlock(&ts->lock);
	cpu_latency_qos_remove_request(&ts->pm_qos_req_irq);
	return IRQ_HANDLED;
}

/*******************************************************
Description:
	Novatek touchscreen check chip version trim function.

return:
	Executive outcomes. 0---NVT IC. -1---not NVT IC.
*******************************************************/
static int32_t nvt_ts_check_chip_ver_trim(struct nvt_ts_hw_reg_addr_info hw_regs)
{
	uint8_t buf[8] = {0};
	int32_t retry = 0;
	int32_t list = 0;
	int32_t i = 0;
	int32_t found_nvt_chip = 0;
	int32_t ret = -1;
	uint8_t enb_casc = 0;

	/* hw reg mapping */
	ts->chip_ver_trim_addr = hw_regs.chip_ver_trim_addr;
	ts->swrst_sif_addr = hw_regs.swrst_sif_addr;
	ts->crc_err_flag_addr = hw_regs.crc_err_flag_addr;

	NVT_LOG("check chip ver trim with chip_ver_trim_addr=0x%06x, "
			"swrst_sif_addr=0x%06x, crc_err_flag_addr=0x%06x\n",
			ts->chip_ver_trim_addr, ts->swrst_sif_addr, ts->crc_err_flag_addr);

	//---Check for 5 times---
	for (retry = 5; retry > 0; retry--) {

		nvt_bootloader_reset();

		nvt_set_page(ts->chip_ver_trim_addr);

		buf[0] = ts->chip_ver_trim_addr & 0x7F;
		buf[1] = 0x00;
		buf[2] = 0x00;
		buf[3] = 0x00;
		buf[4] = 0x00;
		buf[5] = 0x00;
		buf[6] = 0x00;
		CTP_SPI_WRITE(ts->client, buf, 7);

		buf[0] = ts->chip_ver_trim_addr & 0x7F;
		buf[1] = 0x00;
		buf[2] = 0x00;
		buf[3] = 0x00;
		buf[4] = 0x00;
		buf[5] = 0x00;
		buf[6] = 0x00;
		CTP_SPI_READ(ts->client, buf, 7);
		NVT_LOG("buf[1]=0x%02X, buf[2]=0x%02X, buf[3]=0x%02X, buf[4]=0x%02X, buf[5]=0x%02X, buf[6]=0x%02X\n",
			buf[1], buf[2], buf[3], buf[4], buf[5], buf[6]);

		// compare read chip id on supported list
		for (list = 0; list < (sizeof(trim_id_table) / sizeof(struct nvt_ts_trim_id_table)); list++) {
			found_nvt_chip = 0;

			// compare each byte
			for (i = 0; i < NVT_ID_BYTE_MAX; i++) {
				if (trim_id_table[list].mask[i]) {
					if (buf[i + 1] != trim_id_table[list].id[i])
						break;
				}
			}

			if (i == NVT_ID_BYTE_MAX) {
				found_nvt_chip = 1;
			}

			if (found_nvt_chip) {
				NVT_LOG("This is NVT touch IC\n");
				if (trim_id_table[list].mmap->ENB_CASC_REG.addr) {
					/* check single or cascade */
					nvt_read_reg(trim_id_table[list].mmap->ENB_CASC_REG, &enb_casc);
					/* NVT_LOG("ENB_CASC=0x%02X\n", enb_casc); */
					if (enb_casc & 0x01) {
						NVT_LOG("Single Chip\n");
						ts->mmap = trim_id_table[list].mmap;
						ts->is_cascade = false;
					} else {
						NVT_LOG("Cascade Chip\n");
						ts->mmap = trim_id_table[list].mmap_casc;
						ts->is_cascade = true;
					}
				} else {
					/* for chip that do not have ENB_CASC */
					ts->mmap = trim_id_table[list].mmap;
				}
				ts->hw_crc = trim_id_table[list].hwinfo->hw_crc;
				ts->auto_copy = trim_id_table[list].hwinfo->auto_copy;

				/* hw reg re-mapping */
				ts->chip_ver_trim_addr = trim_id_table[list].hwinfo->hw_regs->chip_ver_trim_addr;
				ts->swrst_sif_addr = trim_id_table[list].hwinfo->hw_regs->swrst_sif_addr;
				ts->crc_err_flag_addr = trim_id_table[list].hwinfo->hw_regs->crc_err_flag_addr;

				NVT_LOG("set reg chip_ver_trim_addr=0x%06x, "
						"swrst_sif_addr=0x%06x, crc_err_flag_addr=0x%06x\n",
						ts->chip_ver_trim_addr, ts->swrst_sif_addr, ts->crc_err_flag_addr);

				ret = 0;
				goto out;
			} else {
				ts->mmap = NULL;
				ret = -1;
			}
		}

		msleep(10);
	}

out:
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen check chip version trim loop
	function. Check chip version trim via hw regs table.

return:
	Executive outcomes. 0---NVT IC. -1---not NVT IC.
*******************************************************/
static int32_t nvt_ts_check_chip_ver_trim_loop(void) {
    uint8_t i = 0;
	int32_t ret = 0;

	struct nvt_ts_hw_reg_addr_info hw_regs_table[] = {
		hw_reg_addr_info,
		hw_reg_addr_info_old_w_isp,
		hw_reg_addr_info_legacy_w_isp
	};

    for (i = 0; i < (sizeof(hw_regs_table) / sizeof(struct nvt_ts_hw_reg_addr_info)); i++) {
        //---check chip version trim---
        ret = nvt_ts_check_chip_ver_trim(hw_regs_table[i]);
		if (!ret) {
			break;
		}
    }

	return ret;
}
/*MIPP Start*/
static int32_t nvt_set_pen_hopping_ack(void)
{
	uint8_t buf[8] = {0};
	int32_t ret = 0;
	int32_t i = 0;
	int32_t retry = 5;

	mutex_lock(&ts->lock);
	NVT_LOG("++\n");

	nvt_esd_check_enable(false);

	msleep(35);

	//---set xdata index to EVENT BUF ADDR---
	ret = nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);
	if (ret < 0) {
		NVT_ERR("Set event buffer index fail!\n");
		goto out;
	}

	for (i = 0; i < retry; i++) {
		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0x7C;

		ret = CTP_SPI_WRITE(ts->client, buf, 2);
		if (ret < 0) {
			NVT_ERR("spi write fail!\n");
			goto out;
		}

		usleep_range(20000, 20000);

		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0xFF;
		CTP_SPI_READ(ts->client, buf, 2);
        if (buf[1] == 0x00)
            break;
	}

	if (unlikely(i >= retry)) {
		NVT_ERR("send cmd failed, buf[1] = 0x%02X\n", buf[1]);
		ret = -1;
	} else {
		NVT_LOG("send cmd success, tried %d times\n", i);
		ret = 0;
	}

out:
	mutex_unlock(&ts->lock);
	NVT_LOG("--\n");
	return ret;
}

/*MIPP End*/
static int nvt_ts_check_dt(struct device_node *np)
{
	int i;
	int count;
	struct device_node *node;
	struct drm_panel *panel;

	count = of_count_phandle_with_args(np, "panel", NULL);
	if (count <= 0)
		return 0;

	for (i = 0; i < count; i++) {
		node = of_parse_phandle(np, "panel", i);
		panel = of_drm_find_panel(node);
		of_node_put(node);
		if (!IS_ERR(panel)) {
			active_panel = panel;
			return 0;
		}
	}

	return PTR_ERR(panel);
}

#define ER_VERTICAL 0xBA

/*
 * The panel only looks for a pen while one is connected and awake. The command
 * has to be sent again after each firmware load.
 */
static int nvt_pen_update_status(bool force)
{
	uint8_t buf[3];
	int32_t ret = 0;
	bool enable;

	mutex_lock(&ts->pen_switch_lock);
	enable = ts->pen_bluetooth_connect && ts->pen_awake;
	if (!bTouchIsAwake || (!force && enable == ts->pen_enabled))
		goto out;

	mutex_lock(&ts->lock);
	msleep(35);

	ret = nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);
	if (ret >= 0) {
		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0x7B;
		buf[2] = enable;
		ret = CTP_SPI_WRITE(ts->client, buf, 3);
	}
	mutex_unlock(&ts->lock);

	if (ret < 0)
		NVT_ERR("set pen %s failed\n", enable ? "enable" : "disable");
	else
		ts->pen_enabled = enable;

out:
	mutex_unlock(&ts->pen_switch_lock);
	return ret;
}

static void nvt_pen_release(void)
{
	if (!ts->pen_input_dev)
		return;

	input_report_abs(ts->pen_input_dev, ABS_X, 0);
	input_report_abs(ts->pen_input_dev, ABS_Y, 0);
	input_report_abs(ts->pen_input_dev, ABS_PRESSURE, 0);
	input_report_abs(ts->pen_input_dev, ABS_TILT_X, 0);
	input_report_abs(ts->pen_input_dev, ABS_TILT_Y, 0);
	input_report_abs(ts->pen_input_dev, ABS_DISTANCE, 0);
	input_report_key(ts->pen_input_dev, BTN_TOUCH, 0);
	input_report_key(ts->pen_input_dev, BTN_TOOL_PEN, 0);
	input_report_key(ts->pen_input_dev, BTN_STYLUS, 0);
	input_report_key(ts->pen_input_dev, BTN_STYLUS2, 0);
	input_sync(ts->pen_input_dev);
}

/*
 * Pen connection values: the low four bits hold the pen generation, bit 4 is
 * set on connect and clear on disconnect, -1 forgets all pens. Generations 1-3
 * use another protocol and block the pen input while connected.
 */
static void nvt_pen_set_connection(int value)
{
	int generation = value & 0x0F;
	bool connect = value >> 4;

	if (value == -1) {
		ts->pen_count = 0;
		ts->pen_shield_flag = false;
	} else if (generation >= 4 && generation <= 6) {
		if (connect)
			ts->pen_count++;
		else if (ts->pen_count > 0)
			ts->pen_count--;
	} else if (generation >= 1 && generation <= 3) {
		ts->pen_shield_flag = connect;
	}

	ts->pen_bluetooth_connect = ts->pen_count && !ts->pen_shield_flag;
	ts->pen_awake = ts->pen_bluetooth_connect;
	NVT_LOG("pen value 0x%02X, count %d, enabled %d\n",
		value, ts->pen_count, ts->pen_bluetooth_connect);
}

static int nvt_pen_set_hopping(int value)
{
	int cmd = value & 0xFF;

	if (value < 0)
		return -EINVAL;

	if (cmd == MIPP_PEN_FREQUENCY)
		return nvt_set_pen_hopping_ack();

	/* the touch panel does not need the pen voltage */
	if (cmd == MIPP_PEN_VOLTAGE)
		return 0;

	if (cmd < 1 || cmd > ARRAY_SIZE(ts->pen_pdata->id_table))
		return -EINVAL;

	ts->pen_pdata->id_table[cmd - 1] = (value >> 8) & 0xFF;
	return 0;
}

static int nvt_set_mode_value(void *private, enum touch_mode mode, int value)
{
	switch (mode) {
	case TOUCH_MODE_DOUBLETAP_GESTURE:
		/* the chip can only change this while it is awake */
		if (bTouchIsAwake)
			ts->is_gesture_mode = value;
		else
			ts->gesture_mode_delayed = value;
		return 0;
	case TOUCH_MODE_PEN_CONNECTION:
		nvt_pen_set_connection(value);
		break;
	case TOUCH_MODE_PEN_SLEEP:
		ts->pen_awake = !value;
		break;
	case TOUCH_MODE_PEN_HOPPING:
		return nvt_pen_set_hopping(value);
	default:
		return -EINVAL;
	}

	nvt_pen_update_status(false);
	nvt_pen_release();
	return 0;
}

static int nvt_get_mode_value(void *private, enum touch_mode mode)
{
	switch (mode) {
	case TOUCH_MODE_DOUBLETAP_GESTURE:
		if (ts->gesture_mode_delayed >= 0)
			return ts->gesture_mode_delayed;
		return ts->is_gesture_mode;
	case TOUCH_MODE_PEN_CONNECTION:
		return ts->pen_bluetooth_connect;
	case TOUCH_MODE_PEN_SLEEP:
		return !ts->pen_awake;
	default:
		return -EINVAL;
	}
}

static void nvt_resume_work(struct work_struct *work)
{
	struct nvt_ts_data *ts = container_of(work, struct nvt_ts_data, resume_work);
	nvt_ts_resume(&ts->client->dev);
}

/* Edge rejection for the natural orientation, as after a stock resume */
static int nvt_set_screen_angle(void)
{
	uint8_t buf[2] = { EVENT_MAP_HOST_CMD, ER_VERTICAL };
	int32_t ret;

	mutex_lock(&ts->lock);
	ret = nvt_set_page(ts->mmap->EVENT_BUF_ADDR | EVENT_MAP_HOST_CMD);
	if (ret >= 0)
		ret = CTP_SPI_WRITE(ts->client, buf, 2);
	mutex_unlock(&ts->lock);

	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen driver probe function.

return:
	Executive outcomes. 0---succeed. negative---failed
*******************************************************/
static int32_t nvt_ts_probe(struct spi_device *client)
{
	int32_t ret = 0;
	struct device_node *dp = NULL;
	void *cookie = NULL;

	dp = client->dev.of_node;

	ret = nvt_ts_check_dt(dp);
	if (ret == -EPROBE_DEFER) {
		return ret;
	}

	if (ret) {
		ret = -ENODEV;
		return ret;
	}

	NVT_LOG("start\n");
	/* run SPI transfers with realtime priority */
	if (client->controller->kworker)
		sched_set_fifo(client->controller->kworker->task);

	ts = (struct nvt_ts_data *)kzalloc(sizeof(struct nvt_ts_data), GFP_KERNEL);
	if (ts == NULL) {
		NVT_ERR("failed to allocated memory for nvt ts data\n");
		return -ENOMEM;
	}

	ts->xbuf = (uint8_t *)kzalloc(NVT_XBUF_LEN, GFP_KERNEL);
	if (ts->xbuf == NULL) {
		NVT_ERR("kzalloc for xbuf failed!\n");
		ret = -ENOMEM;
		goto err_malloc_xbuf;
	}

	ts->rbuf = (uint8_t *)kzalloc(NVT_READ_LEN, GFP_KERNEL);
	if(ts->rbuf == NULL) {
		NVT_ERR("kzalloc for rbuf failed!\n");
		ret = -ENOMEM;
		goto err_malloc_rbuf;
	}

	ts->dev_pm_suspend = false;
	init_completion(&ts->dev_pm_resume_completion);

	/*MIPP Start*/
	ts->pen_pdata = NULL;
	/*MIPP End*/
	ts->client = client;
	spi_set_drvdata(client, ts);

	//---prepare for spi parameter---
	if (ts->client->controller->flags & SPI_CONTROLLER_HALF_DUPLEX) {
		NVT_ERR("Full duplex not supported by master\n");
		ret = -EIO;
		goto err_ckeck_full_duplex;
	}
	ts->client->bits_per_word = 8;
	ts->client->mode = SPI_MODE_0;

	ret = spi_setup(ts->client);
	if (ret < 0) {
		NVT_ERR("Failed to perform SPI setup\n");
		goto err_spi_setup;
	}

	NVT_LOG("mode=%d, max_speed_hz=%d\n", ts->client->mode, ts->client->max_speed_hz);

	//---parse dts---
	ret = nvt_parse_dt(&client->dev);
	if (ret) {
		NVT_ERR("parse dt error\n");
		goto err_spi_setup;
	}

	//---request and config GPIOs---
	ret = nvt_gpio_config(ts);
	if (ret) {
		NVT_ERR("gpio config error!\n");
		goto err_gpio_config_failed;
	}

	mutex_init(&ts->lock);
	mutex_init(&ts->xbuf_lock);
  	mutex_init(&ts->pen_switch_lock);
	//---eng reset before TP_RESX high
	nvt_eng_reset();

	// need 10ms delay after POR(power on reset)
	msleep(10);

	//---check chip version trim---
	ret = nvt_ts_check_chip_ver_trim_loop();
	if (ret) {
		NVT_ERR("chip is not identified\n");
		ret = -EINVAL;
		goto err_chipvertrim_failed;
	}

	//---allocate input device---
	ts->input_dev = input_allocate_device();
	if (ts->input_dev == NULL) {
		NVT_ERR("allocate input device failed\n");
		ret = -ENOMEM;
		goto err_input_dev_alloc_failed;
	}

	ts->max_touch_num = TOUCH_MAX_FINGER_NUM;

	ts->int_trigger_type = INT_TRIGGER_TYPE;

	//---set input device info.---
	ts->input_dev->evbit[0] = BIT_MASK(EV_SYN) | BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
	ts->input_dev->keybit[BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH);
	ts->input_dev->propbit[0] = BIT(INPUT_PROP_DIRECT);

	input_mt_init_slots(ts->input_dev, ts->max_touch_num, 0);

	input_set_abs_params(ts->input_dev, ABS_MT_PRESSURE, 0, TOUCH_FORCE_NUM, 0, 0);    //pressure = TOUCH_FORCE_NUM

	input_set_abs_params(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0, TOUCH_MAJOR_MAX_VALUE, 0, 0);

	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_X, 0, TOUCH_MAX_WIDTH - 1, 0, 0);
	input_set_abs_params(ts->input_dev, ABS_MT_POSITION_Y, 0, TOUCH_MAX_HEIGHT - 1, 0, 0);
	// no need to set ABS_MT_TRACKING_ID, input_mt_init_slots() already set it

	sprintf(ts->phys, "input/ts");
	ts->input_dev->name = NVT_TS_NAME;
	ts->input_dev->phys = ts->phys;
	ts->input_dev->id.bustype = BUS_SPI;

	//---register input device---
	ret = input_register_device(ts->input_dev);
	if (ret) {
		NVT_ERR("register input device (%s) failed. ret=%d\n", ts->input_dev->name, ret);
		goto err_input_register_device_failed;
	}

	/*MIPP Start*/
	ret = nvt_pen_device_register(ts);
	if(ret < 0) {
		NVT_ERR("register pen device failed. ret=%d\n", ret);
		goto err_pen_register_device_failed;
	}
	/*MIPP End*/

	if (ts->pen_support) {
		//---allocate pen input device---
		ts->pen_input_dev = input_allocate_device();
		if (ts->pen_input_dev == NULL) {
			NVT_ERR("allocate pen input device failed\n");
			ret = -ENOMEM;
			goto err_pen_input_dev_alloc_failed;
		}

		//---set pen input device info.---
		ts->pen_input_dev->evbit[0] = BIT_MASK(EV_SYN) | BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
		ts->pen_input_dev->keybit[BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH);
		ts->pen_input_dev->keybit[BIT_WORD(BTN_TOOL_PEN)] |= BIT_MASK(BTN_TOOL_PEN);
		//ts->pen_input_dev->keybit[BIT_WORD(BTN_TOOL_RUBBER)] |= BIT_MASK(BTN_TOOL_RUBBER);
		ts->pen_input_dev->keybit[BIT_WORD(BTN_STYLUS)] |= BIT_MASK(BTN_STYLUS);
		ts->pen_input_dev->keybit[BIT_WORD(BTN_STYLUS2)] |= BIT_MASK(BTN_STYLUS2);
		ts->pen_input_dev->propbit[0] = BIT(INPUT_PROP_DIRECT);

		input_set_abs_params(ts->pen_input_dev, ABS_X, 0, PEN_MAX_WIDTH - 1, 0, 0);
		input_set_abs_params(ts->pen_input_dev, ABS_Y, 0, PEN_MAX_HEIGHT - 1, 0, 0);
		input_set_abs_params(ts->pen_input_dev, ABS_PRESSURE, 0, PEN_PRESSURE_MAX, 0, 0);
		input_set_abs_params(ts->pen_input_dev, ABS_DISTANCE, 0, PEN_DISTANCE_MAX, 0, 0);
		input_set_abs_params(ts->pen_input_dev, ABS_TILT_X, PEN_TILT_MIN, PEN_TILT_MAX, 0, 0);
		input_set_abs_params(ts->pen_input_dev, ABS_TILT_Y, PEN_TILT_MIN, PEN_TILT_MAX, 0, 0);

		input_set_capability(ts->pen_input_dev, EV_KEY, KEY_POWER);

		sprintf(ts->pen_phys, "input/pen");
		ts->pen_input_dev->name = NVT_PEN_NAME;
		ts->pen_input_dev->phys = ts->pen_phys;
		ts->pen_input_dev->id.bustype = BUS_SPI;

		//---register pen input device---
		ret = input_register_device(ts->pen_input_dev);
		if (ret) {
			NVT_ERR("register pen input device (%s) failed. ret=%d\n", ts->pen_input_dev->name, ret);
			goto err_pen_input_register_device_failed;
		}
	} /* if (ts->pen_support) */

	//---set int-pin & request irq---
	client->irq = gpio_to_irq(ts->irq_gpio);
	if (client->irq) {
		NVT_LOG("int_trigger_type=%d\n", ts->int_trigger_type);
		ts->irq_enabled = true;
		ret = request_threaded_irq(client->irq, NULL, nvt_ts_work_func,
				ts->int_trigger_type | IRQF_ONESHOT, NVT_SPI_NAME, ts);
		if (ret != 0) {
			NVT_ERR("request irq failed. ret=%d\n", ret);
			goto err_int_request_failed;
		} else {
			nvt_irq_enable(false);
			NVT_LOG("request irq %d succeed\n", client->irq);
		}
	}

	device_init_wakeup(&ts->client->dev, 1);

	nvt_fwu_wq = alloc_workqueue("nvt_fwu_wq", WQ_UNBOUND | WQ_MEM_RECLAIM, 1);
	if (!nvt_fwu_wq) {
		NVT_ERR("nvt_fwu_wq create workqueue failed\n");
		ret = -ENOMEM;
		goto err_create_nvt_fwu_wq_failed;
	}
	INIT_DELAYED_WORK(&ts->nvt_fwu_work, Boot_Update_Firmware);
	// please make sure boot update start after display reset(RESX) sequence
	queue_delayed_work(nvt_fwu_wq, &ts->nvt_fwu_work, msecs_to_jiffies(1000));

	NVT_LOG("NVT_TOUCH_ESD_PROTECT is %d\n", NVT_TOUCH_ESD_PROTECT);
	INIT_DELAYED_WORK(&nvt_esd_check_work, nvt_esd_check_func);
	nvt_esd_check_wq = alloc_workqueue("nvt_esd_check_wq", WQ_MEM_RECLAIM, 1);
	if (!nvt_esd_check_wq) {
		NVT_ERR("nvt_esd_check_wq create workqueue failed\n");
		ret = -ENOMEM;
		goto err_create_nvt_esd_check_wq_failed;
	}
	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));

	//---set device node---

	ts->event_wq = alloc_workqueue("nvt-event-queue", WQ_UNBOUND | WQ_HIGHPRI, 1);
	if (!ts->event_wq) {
		NVT_ERR("ERROR: Cannot create work thread\n");
		ret = -ENOMEM;
		goto err_create_event_wq_failed;
	}
	INIT_WORK(&ts->resume_work, nvt_resume_work);
	INIT_WORK(&ts->online_work, nvt_usb_online_work);

	if (active_panel) {
		cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
				PANEL_EVENT_NOTIFIER_CLIENT_PRIMARY_TOUCH, active_panel,
				&nvt_panel_notifier_callback, ts);
	}

	if (!cookie) {
		NVT_ERR("register qcom panel_event_notifier failed\n");
		ret = -ENODEV;
		goto err_panel_notifier_failed;
	}

	notifier_cookie = cookie;

    ts->power_usb_notifier.notifier_call = nvt_power_usb_notifier_callback;
	ret = power_supply_reg_notifier(&ts->power_usb_notifier);
	if (ret < 0) {
		pr_err("Couldn't register psy notifier ret = %d\n", ret);
		goto err_power_notifier_failed;
	}

	ts->gesture_mode_delayed = -1;
	bTouchIsAwake = 1;

	ts->xiaomi_touch.set_mode_value = nvt_set_mode_value;
	ts->xiaomi_touch.get_mode_value = nvt_get_mode_value;
	ts->xiaomi_touch.private = ts;
	register_xiaomi_touch_client(TOUCH_ID_PRIMARY, &ts->xiaomi_touch);

	NVT_LOG("end\n");

	nvt_irq_enable(true);

	return 0;

err_power_notifier_failed:
	panel_event_notifier_unregister(notifier_cookie);
err_panel_notifier_failed:
	destroy_workqueue(ts->event_wq);
	ts->event_wq = NULL;
err_create_event_wq_failed:
	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}
err_create_nvt_esd_check_wq_failed:
	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}
err_create_nvt_fwu_wq_failed:
	device_init_wakeup(&ts->client->dev, 0);
	free_irq(client->irq, ts);
err_int_request_failed:
	if (ts->pen_support) {
		input_unregister_device(ts->pen_input_dev);
		ts->pen_input_dev = NULL;
	}
err_pen_input_register_device_failed:
	if (ts->pen_support) {
		if (ts->pen_input_dev) {
			input_free_device(ts->pen_input_dev);
			ts->pen_input_dev = NULL;
		}
	}
err_pen_input_dev_alloc_failed:
err_pen_register_device_failed:
	input_unregister_device(ts->input_dev);
	ts->input_dev = NULL;
err_input_register_device_failed:
	if (ts->input_dev) {
		input_free_device(ts->input_dev);
		ts->input_dev = NULL;
	}
err_input_dev_alloc_failed:
err_chipvertrim_failed:
	mutex_destroy(&ts->xbuf_lock);
	mutex_destroy(&ts->lock);
	nvt_gpio_deconfig(ts);
err_gpio_config_failed:
err_spi_setup:
err_ckeck_full_duplex:
	spi_set_drvdata(client, NULL);
	if (ts->rbuf) {
		kfree(ts->rbuf);
		ts->rbuf = NULL;
	}
err_malloc_rbuf:
	if (ts->xbuf) {
		kfree(ts->xbuf);
		ts->xbuf = NULL;
	}
err_malloc_xbuf:
	if (ts) {
		kfree(ts);
		ts = NULL;
	}
	return ret;
}

/*******************************************************
Description:
	Novatek touchscreen driver release function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static void nvt_ts_remove(struct spi_device *client)
{
	NVT_LOG("Removing driver...\n");

    if (ts->event_wq) {
        destroy_workqueue(ts->event_wq);
        ts->event_wq = NULL;
    }

	if (active_panel && notifier_cookie)
		panel_event_notifier_unregister(notifier_cookie);

    power_supply_unreg_notifier(&ts->power_usb_notifier);

	unregister_xiaomi_touch_client(TOUCH_ID_PRIMARY);

	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		nvt_esd_check_enable(false);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}

	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}

	device_init_wakeup(&ts->client->dev, 0);

	nvt_irq_enable(false);
	free_irq(client->irq, ts);

	mutex_destroy(&ts->xbuf_lock);
	mutex_destroy(&ts->lock);

	nvt_gpio_deconfig(ts);

	if (ts->pen_support) {
		if (ts->pen_input_dev) {
			input_unregister_device(ts->pen_input_dev);
			ts->pen_input_dev = NULL;
		}
	}

	if (ts->input_dev) {
		input_unregister_device(ts->input_dev);
		ts->input_dev = NULL;
	}

	spi_set_drvdata(client, NULL);

	kfree(ts->rbuf);

	if (ts->xbuf) {
		kfree(ts->xbuf);
		ts->xbuf = NULL;
	}

	/*MIPP Start*/
	if(ts->pen_pdata) {
		nvt_pen_device_release(ts);
		ts->pen_pdata = NULL;
	}
	/*MIPP End*/

	if (ts) {
		kfree(ts);
		ts = NULL;
	}

}

static void nvt_ts_shutdown(struct spi_device *client)
{
	NVT_LOG("Shutdown driver...\n");

	nvt_irq_enable(false);

	if (active_panel && notifier_cookie)
		panel_event_notifier_unregister(notifier_cookie);

    power_supply_unreg_notifier(&ts->power_usb_notifier);

    if (ts->event_wq) {
        destroy_workqueue(ts->event_wq);
        ts->event_wq = NULL;
    }

	unregister_xiaomi_touch_client(TOUCH_ID_PRIMARY);

	if (nvt_esd_check_wq) {
		cancel_delayed_work_sync(&nvt_esd_check_work);
		nvt_esd_check_enable(false);
		destroy_workqueue(nvt_esd_check_wq);
		nvt_esd_check_wq = NULL;
	}

	if (nvt_fwu_wq) {
		cancel_delayed_work_sync(&ts->nvt_fwu_work);
		destroy_workqueue(nvt_fwu_wq);
		nvt_fwu_wq = NULL;
	}

	device_init_wakeup(&ts->client->dev, 0);
/*MIPP Start*/
	if(ts->pen_pdata) {
		nvt_pen_device_release(ts);
		ts->pen_pdata = NULL;
	}
/*MIPP End*/
}

/*******************************************************
Description:
	Novatek touchscreen driver suspend function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_ts_suspend(struct device *dev)
{
	uint8_t buf[4] = {0};
	uint32_t i = 0;

	if (!bTouchIsAwake) {
		NVT_LOG("Touch is already suspend\n");
		return 0;
	}

	if (!ts->is_gesture_mode)
		nvt_irq_enable(false);

	NVT_LOG("cancel delayed work sync\n");
	cancel_delayed_work_sync(&nvt_esd_check_work);
	nvt_esd_check_enable(false);

	mutex_lock(&ts->lock);

	NVT_LOG("start\n");

	bTouchIsAwake = 0;

	if (ts->is_gesture_mode) {
		msleep(35);
		//---write command to stop looking for a pen---
		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0x7B;
		buf[2] = 0;
		CTP_SPI_WRITE(ts->client, buf, 3);
		msleep(20);
		//---write command to enter "wakeup gesture mode"---
		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0x13;
		CTP_SPI_WRITE(ts->client, buf, 2);
		ts->irq_wake = !enable_irq_wake(ts->client->irq);
		NVT_LOG("Enabled touch wakeup gesture\n");
	} else {
		//---write command to enter "deep sleep mode"---
		buf[0] = EVENT_MAP_HOST_CMD;
		buf[1] = 0x11;
		CTP_SPI_WRITE(ts->client, buf, 2);
		NVT_LOG("power off, enter sleep mode\n");
	}

	msleep(50);
	mutex_unlock(&ts->lock);

	/* release all touches */
	for (i = 0; i < ts->max_touch_num; i++) {
		input_mt_slot(ts->input_dev, i);
		input_report_abs(ts->input_dev, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(ts->input_dev, ABS_MT_PRESSURE, 0);
		input_mt_report_slot_state(ts->input_dev, MT_TOOL_FINGER, 0);
	}
	input_report_key(ts->input_dev, BTN_TOUCH, 0);
	input_sync(ts->input_dev);

	/* release pen event */
	if (ts->pen_support) {
		input_report_abs(ts->pen_input_dev, ABS_X, 0);
		input_report_abs(ts->pen_input_dev, ABS_Y, 0);
		input_report_abs(ts->pen_input_dev, ABS_PRESSURE, 0);
		input_report_abs(ts->pen_input_dev, ABS_TILT_X, 0);
		input_report_abs(ts->pen_input_dev, ABS_TILT_Y, 0);
		input_report_abs(ts->pen_input_dev, ABS_DISTANCE, 0);
		input_report_key(ts->pen_input_dev, BTN_TOUCH, 0);
		input_report_key(ts->pen_input_dev, BTN_TOOL_PEN, 0);
		input_report_key(ts->pen_input_dev, BTN_STYLUS, 0);
		input_report_key(ts->pen_input_dev, BTN_STYLUS2, 0);
		input_sync(ts->pen_input_dev);
	}

	NVT_LOG("end\n");

	return 0;
}

/*******************************************************
Description:
	Novatek touchscreen driver resume function.

return:
	Executive outcomes. 0---succeed.
*******************************************************/
static int32_t nvt_ts_resume(struct device *dev)
{
	if (bTouchIsAwake) {
		NVT_LOG("Touch is already resume\n");
		return 0;
	}

	mutex_lock(&ts->lock);

	NVT_LOG("start\n");

	// please make sure display reset(RESX) sequence and mipi dsi cmds sent before this
	if (nvt_update_firmware(nvt_tp_fw_name)) {
		NVT_ERR("download firmware failed, ignore check fw state\n");
	} else {
		nvt_check_fw_reset_state(RESET_STATE_REK);
	}

	if (ts->irq_wake) {
		disable_irq_wake(ts->client->irq);
		ts->irq_wake = false;
	}
	nvt_irq_enable(true);

	nvt_esd_check_enable(false);
	queue_delayed_work(nvt_esd_check_wq, &nvt_esd_check_work,
			msecs_to_jiffies(NVT_TOUCH_ESD_CHECK_PERIOD));

	bTouchIsAwake = 1;

	mutex_unlock(&ts->lock);
	nvt_set_screen_angle();

	if (ts->gesture_mode_delayed >= 0) {
		ts->is_gesture_mode = ts->gesture_mode_delayed;
		ts->gesture_mode_delayed = -1;
	}

	nvt_pen_update_status(true);

	nvt_ts_usb_plugin_handler(current_usb_online);

	NVT_LOG("end\n");

	return 0;
}

static void nvt_panel_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification, void *client_data)
{
	struct nvt_ts_data *ts = client_data;

	if (!notification) {
		NVT_ERR("Invalid notification\n");
		return;
	}

	NVT_LOG("Notification type:%d, early_trigger:%d",
			notification->notif_type,
			notification->notif_data.early_trigger);

	switch (notification->notif_type) {
		case DRM_PANEL_EVENT_UNBLANK:
			if (notification->notif_data.early_trigger)
				NVT_LOG("resume notification pre commit\n");
			else {
                flush_workqueue(ts->event_wq);
                queue_work(ts->event_wq, &ts->resume_work);
				//nvt_ts_resume(&ts->client->dev);
			}
			break;

		case DRM_PANEL_EVENT_BLANK:
			if (notification->notif_data.early_trigger) {
                flush_workqueue(ts->event_wq);
				nvt_ts_suspend(&ts->client->dev);
			}
			else
				NVT_LOG("suspend notification post commit\n");
			break;

		case DRM_PANEL_EVENT_BLANK_LP:
			NVT_LOG("received lp event\n");
			break;

		case DRM_PANEL_EVENT_FPS_CHANGE:
			NVT_LOG("Received fps change old fps:%d new fps:%d\n",
					notification->notif_data.old_fps,
					notification->notif_data.new_fps);
			break;
		default:
			NVT_LOG("notification serviced :%d\n",
					notification->notif_type);
			break;
	}
}

static int nvt_ts_pm_suspend(struct device *dev)
{
	ts->dev_pm_suspend = true;
	reinit_completion(&ts->dev_pm_resume_completion);

	return 0;
}

static int nvt_ts_pm_resume(struct device *dev)
{
	ts->dev_pm_suspend = false;
	complete(&ts->dev_pm_resume_completion);

	return 0;
}

static const struct dev_pm_ops nvt_ts_dev_pm_ops = {
	.suspend = nvt_ts_pm_suspend,
	.resume  = nvt_ts_pm_resume,
};

static const struct spi_device_id nvt_ts_id[] = {
	{ NVT_SPI_NAME, 0 },
	{ }
};

static struct of_device_id nvt_match_table[] = {
	{ .compatible = "novatek,NVT-ts-spi",},
	{ },
};

static struct spi_driver nvt_spi_driver = {
	.probe		= nvt_ts_probe,
	.remove		= nvt_ts_remove,
	.shutdown	= nvt_ts_shutdown,
	.id_table	= nvt_ts_id,
	.driver = {
		.name	= NVT_SPI_NAME,
		.owner	= THIS_MODULE,
		.of_match_table = nvt_match_table,
		.pm = &nvt_ts_dev_pm_ops,
	},
};

/*******************************************************
Description:
	Driver Install function.

return:
	Executive Outcomes. 0---succeed. not 0---failed.
********************************************************/

char nvt_tp_fw_name[24] = {0};

static int32_t __init nvt_driver_init(void)
{
	int32_t ret = 0;
    struct device_node *pDeviceNode;
    const char* data = NULL;
    unsigned long size = 0;

	NVT_LOG("start\n");
    pDeviceNode = of_find_node_by_path("/chosen");
    if (pDeviceNode) {
        data = of_get_property(pDeviceNode,"bootargs",(int *)&size);
        if (!data) {
            NVT_ERR("Invalid lcm name\n");
            return -1;
        }

        //NVT_LOG("nvt_driver_init bootargs: %s", data);

        memset(nvt_tp_fw_name, 0, sizeof(nvt_tp_fw_name));

        if (strstr(data, "msm_drm.dsi_display_lockdown=44")) {
            strcpy(nvt_tp_fw_name, BOOT_UPDATE_FIRMWARE_NAME_BOE);
            NVT_LOG("nt36532 boe succeed, nvt_tp_fw_name=%s\n", nvt_tp_fw_name);
        }
        else if (strstr(data, "msm_drm.dsi_display_lockdown=53")) {
            strcpy(nvt_tp_fw_name, BOOT_UPDATE_FIRMWARE_NAME_CSOT);
            NVT_LOG("nt36532 csot succeed, nvt_tp_fw_name=%s\n", nvt_tp_fw_name);
        }
        else {
                NVT_ERR("Unkown lcd");
                //return -1;
            }
        }

	//---add spi driver---
	ret = spi_register_driver(&nvt_spi_driver);
	if (ret) {
		NVT_ERR("failed to add spi driver");
		goto err_driver;
	}

	NVT_LOG("finished\n");

err_driver:
	return ret;
}

/*******************************************************
Description:
	Driver uninstall function.

return:
	n.a.
********************************************************/
static void __exit nvt_driver_exit(void)
{
	spi_unregister_driver(&nvt_spi_driver);
}

module_init(nvt_driver_init);
module_exit(nvt_driver_exit);

MODULE_DESCRIPTION("Novatek Touchscreen Driver");
MODULE_LICENSE("GPL");
