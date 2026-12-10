/**
 * @file   nu1668.c
 * @author  <colin>
 * @date   2019-04-09
 *
 * @brief
 *
 *
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/sched.h>
#include <linux/i2c.h>
#include <linux/sysfs.h>
#include <linux/power_supply.h>
#include <asm/unaligned.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/interrupt.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/ioctl.h>
#include <asm/uaccess.h>

#include <linux/firmware.h>
#include <linux/spinlock.h>
#include <linux/kthread.h>

#include "nu1668.h"
//#include "nu1668_fw_00.h"

#define nu1668_DRIVER_NAME      "nu1668"

#define MTP_FW_HEX_NVT_PATH	"/data/1668_A1.bin"

static struct nu1668_chg *g_chip;

static u8 g_fw_l;
static u8 g_fw_h; 

struct nu1668_chg {
	char *name;
	struct i2c_client *client;
	struct device *dev;
	struct regmap       *regmap;
	unsigned int irq_gpio;
    unsigned int wl_txon_gpio;
    unsigned int wl_det_gpio;
	int wl_det_gpio_irq;
	int online;
	struct delayed_work    wpc_fw_update_work;
	struct delayed_work    wireless_work;
	struct delayed_work    wireless_int_work;
	struct delayed_work    wireless_det_work;
	struct delayed_work    rx_sys_op_mode_read_work;
	struct delayed_work    rx_current_step_config_work;
	struct delayed_work    wireless_read_tx_reg_work;
	struct delayed_work    wireless_tx_reg_monitor_work;
	struct mutex    wireless_chg_fw_update_lock;
	struct mutex    wireless_chg_lock;
	struct mutex    wireless_chg_int_lock;
	struct mutex    wireless_chg_current_step_lock;
	spinlock_t 		sp_lock;

	struct power_supply    *nu1668_psy;
	struct power_supply_desc    nu1668_psy_d;
	struct power_supply *bat_psy;
	struct power_supply *wip_psy;
	struct power_supply *usb_psy;

	u8 *fw_bin;
	int fw_len;

	const struct firmware *firm_data_bin;
	bool  is_tx_mode;
	bool  is_force_upgrade_fw;
	bool  is_wl_det;
	bool  is_update_fw;
	bool  have_conflict_irq_flag;

	unsigned int target_current;
	u8 step_count;
	u8 temp_count;

	int read_sys_op_mode_retry_time;
	char *envp[2];

};

void reconfig_wls_tx_mode(void);
void set_wls_tx_mode(bool index);

static int get_wls_det_gpio_val(struct nu1668_chg *chip)
{
	return gpio_get_value_cansleep(chip->wl_det_gpio);
}

#define MFC_AP2MFC_CMD_L_REG				0x1204
#define MFC_AP2MFC_CMD_H_REG				0x1205

static int mfc_reg_read(struct nu1668_chg *chip, u16 addr, u8 *val)
{
	unsigned int temp;
	int rc;

	rc = regmap_read(chip->regmap, addr, &temp);
	if (rc >= 0) {
		*val = (u8)temp;
		//dev_err(chip->dev, "[nu1668] [%s] [0x%04x] = [0x%x] \n", __func__, addr, *val);
	}
	return rc;
}

static int mfc_reg_write(struct nu1668_chg *chip, u16 addr, u8 val)
{
	int rc = 0;

	rc = regmap_write(chip->regmap, addr, val);
	if (rc >= 0)
	{
		//dev_err(chip->dev, "[nu1668] [%s] [0x%04x] = [0x%x] \n", __func__, addr, *val);
	}

	return rc;
}

//read IIC register data and opration its bit value.
static int mfc_reg_update(struct nu1668_chg *chip, u16 reg, u8 val, u8 mask)
{
	//val = 0b 0000 0001
	//ms = 0b 1111 1110
	unsigned char data[3] = {reg >> 8, reg & 0xff, val};
	u8 data2;
	int ret;

	if (chip->is_update_fw) {
		dev_err(chip->dev, "%s: can not access to reg during fw update\n", __func__);
		return -1;
	}

	ret = mfc_reg_read(chip, reg, &data2);
	if (ret >= 0) {
		u8 old_val = data2 & 0xff;
		u8 new_val = (val & mask) | (old_val & (~mask));

		data[2] = new_val;
		//mutex_lock(&chip->io_lock);
		ret = i2c_master_send(chip->client, data, 3);
		//mfc_check_i2c_error(chip, (ret < 3));
		//mutex_unlock(&charger->io_lock);
		if (ret < 3) {
			dev_err(chip->dev, "%s: i2c write error, reg: 0x%x, ret: %d\n",
				__func__, reg, ret);
			return ret < 0 ? ret : -EIO;
		}
	}
	mfc_reg_read(chip, reg, &data2);

	return ret;
}

static void mfc_set_cmd_l_reg(struct nu1668_chg *chip, u8 val, u8 mask)
{
	u8 temp = 0;
	int ret = 0, i = 0;

	do {
		dev_info(chip->dev, "%s: value : %d\n", __func__, val);
		ret = mfc_reg_update(chip, MFC_AP2MFC_CMD_L_REG, val, mask); // command
		if (ret >= 0) {
			usleep_range(10000, 11000);
			ret = mfc_reg_read(chip, MFC_AP2MFC_CMD_L_REG, &temp); // check out set bit exists
			if (temp != 0)
				dev_info(chip->dev, "%s: CMD is not clear yet, cnt = %d\n", __func__, i);
			if (ret < 0 || i > 3)
				break;
		}
		i++;
	} while ((temp != 0) && (i < 3));
}

static int mfc_reg_multi_read(struct nu1668_chg *chip, u16 addr, u8 *buf, u32 size)
{
    return regmap_bulk_read(chip->regmap, addr, buf, size);
}


static int mfc_reg_multi_write(struct nu1668_chg *chip, u16 addr, u8 *val, u32 size)
{
    return regmap_bulk_write(chip->regmap, addr, val, size);
}


#define MFC_VOUT_4_5V	0
#define MFC_VOUT_5V	1
#define MFC_VOUT_5_5V	2
#define MFC_VOUT_6V	3
#define MFC_VOUT_7V	4
#define MFC_VOUT_8V	5
#define MFC_VOUT_9V	6
#define MFC_VOUT_10V	7
#define MFC_VOUT_11V	8
#define MFC_VOUT_12V	9
#define MFC_VOUT_12_5V	10

static const u16 mfc_nu1668_vout_val16[] = {
	0x000A, /* MFC_VOUT_4_5V */
	0x000F, /* MFC_VOUT_5V */
	0x0014, /* MFC_VOUT_5_5V */
	0x0019, /* MFC_VOUT_6V */
	0x0023, /* MFC_VOUT_7V */
	0x002D, /* MFC_VOUT_8V */
	0x0037, /* MFC_VOUT_9V */
	0x0041, /* MFC_VOUT_10V */
	0x004B, /* MFC_VOUT_11V */
	0x0055, /* MFC_VOUT_12V */
	0x005A, /* MFC_VOUT_12_5V */
	0x000C, /* MFC_VOUT_OTG, 4.7V */
};

static void nu1668_set_vout(struct nu1668_chg *chip, int vout)
{
	u8 data = 0;

	// Vout = value * 0.1 (V) + 3.5 (V).
	data = mfc_nu1668_vout_val16[vout] & 0xff;
	mfc_reg_write(chip, MFC_VOUT_SET_L_REG, data);
}

static int nu1668_toggle_ldo(struct nu1668_chg *chip)
{
	u8 data = 0;
	int ret;
	
	ret = mfc_reg_read(chip, MFC_AP2MFC_CMD_L_REG, &data);
	pr_info("%s: data = %d \n", __func__, data);
	data = data|0x02;
	pr_info("%s: data = %d \n", __func__, data);
	ret = mfc_reg_write(chip, MFC_AP2MFC_CMD_L_REG, data);

	return ret;
}

static int nu1668_LOD_enable(struct nu1668_chg *chip, bool on)
{
	u8 is_vout_on = 0;
    	int ret;
		
	if (!on) {
		pr_info("%s: LDO disable \n", __func__);

		ret = mfc_reg_read(chip, MFC_STATUS_L_REG, &is_vout_on);
		is_vout_on = is_vout_on >> 7;
		pr_info("%s: before:LDO STAT(%d)\n", __func__, is_vout_on);
		//if(is_vout_on) {
			nu1668_toggle_ldo(chip);
		//}

		msleep(500);

		ret = mfc_reg_read(chip, MFC_STATUS_L_REG, &is_vout_on);		
		is_vout_on = is_vout_on >> 7;
		pr_info("%s: after:LDO STAT(%d)\n", __func__, is_vout_on);
	} else {
		pr_info("%s: LDO enable \n", __func__);

		nu1668_set_vout(chip, MFC_VOUT_5V);

		msleep(300);
		nu1668_toggle_ldo(chip);
		msleep(400);
		
		ret = mfc_reg_read(chip, MFC_STATUS_L_REG, &is_vout_on);
		is_vout_on = is_vout_on >> 7;
		pr_info("%s: LDO STAT(%d)\n", __func__, is_vout_on);
	}

	return ret;
}

static void nu1668_vout_enable(int on_off)
{
	if (on_off) {
		gpio_direction_output(g_chip->wl_txon_gpio, 1);
		msleep(10);
	} else {
		gpio_direction_output(g_chip->wl_txon_gpio, 0);
	}
	pr_info("%s on_off = %d\n", __func__, on_off);
}

static int nu1668_get_firmware_version(struct nu1668_chg *chip)
{
	int ver_minor = -1;
	int ret;
	u8 fw_minor[2] = {0, };

	pr_info("%s: called by (%ps)\n", __func__, __builtin_return_address(0));
	ret = mfc_reg_multi_read(chip, MFC_FW_MINOR_REV_L_REG, fw_minor, 2);
	ver_minor = fw_minor[0] | (fw_minor[1] << 8);
	pr_info("%s: rx minor firmware version 0x%04x\n", __func__, ver_minor);

	return ver_minor; 
}

static int nu1668_get_chip_id(struct nu1668_chg *chip)
{
	u16 chip_id = 0;
	int ret;
	u8 read_buf[2];

	ret = mfc_reg_multi_read(chip, MFC_CHIP_ID_L_REG, read_buf, 2);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read 0x1258 reg failed, read_buf0[0x%x],read_buf1[0x%x] \n", 
				    __func__, read_buf[0],read_buf[1]);
		return -EINVAL;
	}

	chip_id = read_buf[1]*256 + read_buf[0];
	dev_info(chip->dev, "[nu1668] [%s] chip_id = 0x%x \n", __func__, chip_id);

	return chip_id;
}


#define MFC_NEGO_DONE_POWER_REG			        0x0021
#define MFC_POTENTIAL_LOAD_POWER_REG			0x0022
#define MFC_NEGOTIABLE_LOAD_POWER_REG			0x0023

enum wls_mode {
	wls_bpp_mode = 1,
	wls_epp_mode_one = 2,
	wls_epp_mode_two = 7,
};

#define wls_current_one_step 100    // 100mA one step

u8 g_rx_op_mode = 0;
u8 g_nego_done_power = 0;
u8 g_potential_load_power = 0;
u8 g_negotiable_load_power = 0;
static int nu1668_get_sys_op_Mode(struct nu1668_chg *chip)
{
	int ret;
	u8 buf_val = 0;
	u8 min_power = 0;

	ret = mfc_reg_read(chip, MFC_SYS_OP_MODE_REG, &buf_val);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read MFC_SYS_OP_MODE_REG reg failed! \n", __func__);
		return -EINVAL;
	}

	/* g_rx_op_mode : 1 is   BPP mode
	 * g_rx_op_mode : 2/7 is EPP mode (7 is EPP nego pass, will become 2 late)
	 */
	g_rx_op_mode = buf_val >> 5;
	dev_info(chip->dev, "[nu1668] [%s] g_rx_op_mode = 0x%x \n", __func__, g_rx_op_mode);

	if ((g_rx_op_mode == wls_epp_mode_one) || (g_rx_op_mode == wls_epp_mode_two)) {
		/* g_nego_done_power
		* g_potential_load_power
		* g_negotiable_load_power
		* All used to represent the EPP power value
		* Most of the time, these values are the same
		* Select the min of them to use
		*/
		ret = mfc_reg_read(chip, MFC_NEGO_DONE_POWER_REG, &buf_val);
		if (ret < 0) {
			dev_err(chip->dev, "[nu1668] [%s] Read MFC_NEGO_DONE_POWER_REG reg failed! \n", __func__);
			return -EINVAL;
		}
		g_nego_done_power = buf_val * 2 / 10;

		ret = mfc_reg_read(chip, MFC_POTENTIAL_LOAD_POWER_REG, &buf_val);
		if (ret < 0) {
			dev_err(chip->dev, "[nu1668] [%s] Read MFC_POTENTIAL_LOAD_POWER_REG reg failed! \n", __func__);
			return -EINVAL;
		}
		g_potential_load_power = buf_val * 2 / 10;

		ret = mfc_reg_read(chip, MFC_NEGOTIABLE_LOAD_POWER_REG, &buf_val);
		if (ret < 0) {
			dev_err(chip->dev, "[nu1668] [%s] Read MFC_NEGOTIABLE_LOAD_POWER_REG reg failed! \n", __func__);
			return -EINVAL;
		}
		g_negotiable_load_power = buf_val * 2 / 10;

		// select the min power value for EPP
		min_power = g_nego_done_power;
		if (g_potential_load_power < min_power)
			min_power = g_potential_load_power;
		if (g_negotiable_load_power < min_power)
			min_power = g_negotiable_load_power;

		dev_info(chip->dev, "[%s] g_nego_done_power = %d, g_potential_load_power = %d, g_negotiable_load_power = %d, min_power = %d\n",
						 __func__, g_nego_done_power, g_potential_load_power, g_negotiable_load_power, min_power);
		if (min_power == 0)
			return -EINVAL;
	}

	switch (g_rx_op_mode) {
		case wls_bpp_mode:
			chip->target_current = 800;
			chip->step_count = chip->target_current / wls_current_one_step;
		break;

		case wls_epp_mode_one:
		case wls_epp_mode_two:
			if (min_power < 10) {
				chip->target_current = 400;
				chip->step_count = chip->target_current / wls_current_one_step;
			} else if (min_power >= 10 && min_power < 15) {
				chip->target_current = 800;
				chip->step_count = chip->target_current / wls_current_one_step;
			} else if (min_power == 15) {
				chip->target_current = 1200;
				chip->step_count = chip->target_current / wls_current_one_step;
			}
		break;

		default:
			chip->target_current = 0;
			chip->step_count = 0;
			dev_err(chip->dev, "[nu1668] [%s] wls_mode unkonw type\n", __func__);
		break;
	}

     return ret;
}

static int nu1668_get_adc(struct nu1668_chg *chip, int adc_type)
{
	int ret = 0;
	int value = 0;
	u8 read_buf[2] = {0,};

	dev_info(chip->dev, "[nu1668] [%s] enter!!! \n", __func__);

	switch (adc_type) {
		case MFC_ADC_VOUT:
			ret = mfc_reg_multi_read(chip, MFC_ADC_VOUT_L_REG, read_buf, 2);
			if (ret < 0) {
				dev_err(chip->dev, "[nu1668] [%s] Read 0x127A reg failed, read_buf0[0x%x],read_buf1[0x%x] \n", 
						    __func__, read_buf[0],read_buf[1]);
				return -EINVAL;
			}

			value = read_buf[1]*256 + read_buf[0];
			dev_info(chip->dev, "[nu1668] [%s] vout = %d \n", __func__, value);
			break;

		case MFC_ADC_VRECT:
			ret = mfc_reg_multi_read(chip, MFC_ADC_VRECT_L_REG, read_buf, 2);
			if (ret < 0) {
				dev_err(chip->dev, "[nu1668] [%s] Read 0x127C reg failed, read_buf0[0x%x],read_buf1[0x%x] \n", 
						    __func__, read_buf[0],read_buf[1]);
				return -EINVAL;
			}

			value = read_buf[1]*256 + read_buf[0];
			dev_info(chip->dev, "[nu1668] [%s] vrect = %d \n", __func__, value);
			break;

		case MFC_ADC_RX_IOUT:
			ret = mfc_reg_multi_read(chip, MFC_ADC_IOUT_L_REG, read_buf, 2);
			if (ret < 0) {
				dev_err(chip->dev, "[nu1668] [%s] Read 0x127E reg failed, read_buf0[0x%x],read_buf1[0x%x] \n", 
						    __func__, read_buf[0],read_buf[1]);
				return -EINVAL;
			}
			value = read_buf[1]*256 + read_buf[0];
			dev_info(chip->dev, "[nu1668] [%s] iout = %d \n", __func__, value);
			break;

		case MFC_ADC_DIE_TEMP:
			ret = mfc_reg_multi_read(chip, MFC_ADC_DIE_TEMP_L_REG, read_buf, 2);
			if (ret < 0) {
				dev_err(chip->dev, "[nu1668] [%s] Read 0x1280 reg failed, read_buf0[0x%x],read_buf1[0x%x] \n", 
						    __func__, read_buf[0],read_buf[1]);
				return -EINVAL;
			}

			value = read_buf[1]*256 + read_buf[0];
			value *= 1013;
			value >>= 14;

			if (0 == value)
			    value = 0;
			else
			    value = value - 267;
			break;

		default:
			break;
	}

	return value;
}


bool nu1668_check_i2c_error(struct nu1668_chg *chip)	
{
	int ret;
	u8 read_data = 0;

	ret = mfc_reg_write(chip, NU1668_GEN_REQUEST_0_REG, 0x88);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write 0x0000 reg failed!\n", __func__);
		return -EINVAL;
	}

	msleep(10);

	ret = mfc_reg_read(chip, NU1668_GEN_REQUEST_0_REG, &read_data);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read 0x0000 reg failed!\n", __func__);
		return -EINVAL;
	}

	dev_info(chip->dev, "[nu1668] [%s] read_data=0x%x \n",__func__, read_data);

	if (read_data == 0x88) {
		return true;
	} else {
		return false;
	}
}

////////updata fw//////////////
static int nu1668_mtp_unlock(struct nu1668_chg *chip)
{
	int ret;

	dev_info(chip->dev, "[nu1668] [%s] enter \n", __func__);

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0x2d);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0xd2);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0x22);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0xdd);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_KEY0_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2018 reg failed!\n", __func__);
		return -EINVAL;
	}
	
	ret = mfc_reg_write(chip, NU1668_KEY1_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2019 reg failed!\n", __func__);
		return -EINVAL;
	}	
		
	return ret;
}


static int nu1668_mtp_enter_test_mode(struct nu1668_chg *chip)
{
	int ret;
	ret = mfc_reg_write(chip, NU1668_SP_CTRL0_REG, 0x41);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0090 reg failed!\n", __func__);
		return -EINVAL;
	}

	return ret;
}


static int nu1668_init_mtp_read_function(struct nu1668_chg *chip)
{
	int ret;

	ret = mfc_reg_write(chip, NU1668_TEST_MODE_CTRL_0_REG, 0x80);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_1000 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_MTP_SECTOR_REG, 0xff);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0012 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_MTP_ADDR_0_REG, 0x1F);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0010 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_MTP_ADDR_1_REG, 0xfe);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0011 reg failed!\n", __func__);
		return -EINVAL;
	}

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_0_REG, 0x0c);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0017 reg failed!\n", __func__);
		return -EINVAL;
	}	

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_OP_REG, 0xa5);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_001a reg failed!\n", __func__);
		return -EINVAL;
	}

	return ret;
}


static int nu1668_mtp_read_end(struct nu1668_chg *chip)
{
	int ret;
	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_OP_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_001A reg failed!\n", __func__);
		return false;
	}	

	ret = mfc_reg_write(chip, NU1668_TM_EN_ANA_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2020 reg failed!\n", __func__);
		return false;
	}	

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0x00);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_2017 reg failed!\n", __func__);
		return false;
	}

	return ret;
}


static int nu1668_mtp_disable_mcu(struct nu1668_chg *chip)
{
	int ret;

	dev_info(chip->dev, "[nu1668] [%s] enter \n", __func__);

	ret = mfc_reg_write(chip, NU1668_TEST_MODE_CTRL_0_REG, 0x90);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_GEN_OPT0_BYTE2_REG, 0x10);
	if (ret < 0)
		return -EINVAL;

	return ret;
}

static int nu1668_write_mtp_addr(struct nu1668_chg *chip)
{
	int ret;

	dev_info(chip->dev, "[nu1668] [%s] enter \n", __func__);

	ret = mfc_reg_write(chip, NU1668_MTP_SECTOR_REG, 0xff);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Write NU1668_REG_0012 reg failed!\n", __func__);
		return -EINVAL;
	}

	return ret;
}


static int nu1668_mtp_write_end(struct nu1668_chg *chip)
{
	int ret;

	dev_info(chip->dev, "[nu1668] [%s] enter \n", __func__);

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_OP_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_GENERAL_REG_000F, 0x5A);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_TEST_MODE_CTRL_0_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_TEST_MODE_VECTOR_1_REG, 0x20);
	if (ret < 0)
		return -EINVAL;

	msleep(10);

	ret = mfc_reg_write(chip, NU1668_TEST_MODE_VECTOR_1_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_TM_EN_ANA_REG, 0x00);
	if (ret < 0)
		return -EINVAL;


	ret = mfc_reg_write(chip, NU1668_KEY0_REG, 0x00);
	if (ret < 0)
		return -EINVAL;


	ret = mfc_reg_write(chip, NU1668_KEY1_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_KEY_OPEN_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	return ret;
}



static int nu1668_mtp_init(struct nu1668_chg *chip, const u8 *data)
{
	int ret;

	pr_info("[nu1668] [%s] enter: 0x%x, 0x%x, 0x%x, 0x%x\n", __func__,
		0xff&(~data[3]), 0xff&(~data[2]), 0xff&(~data[1]), 0xff&(~data[0]));

	/* initialize */
	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_0_REG, 0x01);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_WDATA_0_REG, (0xff&(~data[3])));
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_WDATA_1_REG, (0xff&(~data[2])));
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_WDATA_2_REG, (0xff&(~data[1])));
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_WDATA_3_REG, (0xff&(~data[0])));
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_2_REG, 0x01);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_2_REG, 0x00);
	if (ret < 0)
		return -EINVAL;

	ret = mfc_reg_write(chip, NU1668_MTP_CTRL_OP_REG, 0x5a);
	if (ret < 0)
		return -EINVAL;

	return ret;
}



static int nu1668_mtp_write_data(struct nu1668_chg *chip, const u8 *fw_data, int length)
{
	int ret;
	//u8 busy, wrfail;
	int i = 0;
	//int j = 0;
	//u8 read_data = 0;
	u8 data_length = 0;
	u8 sBuf[4] = {0, };

	/* write firmware data to mtp */
	for (i = 0; i < length; i += 4) {
		if (i%4096 == 0) { //Each sector has 4090 bytes of data, and the delay between sectors is 20ms
			msleep(20);
			pr_info("[nu1668] i=%d\n", i);
		}

		sBuf[0] = (0xff&(~fw_data[i+3]));
		sBuf[1] = (0xff&(~fw_data[i+2]));
		sBuf[2] = (0xff&(~fw_data[i+1]));
		sBuf[3] = (0xff&(~fw_data[i+0]));
		data_length = 4;
		ret = mfc_reg_multi_write(chip, NU1668_MTP_WDATA_0_REG, sBuf, data_length);
		//ret = mfc_nu1668_reg_multi_write(chip, NU1668_MTP_WDATA_0_REG, sBuf, data_length);
		if (ret < 0) {
			pr_err("%s: failed to multi_write (ret=%d, i=%d)\n", __func__, ret, i);
			return -EINVAL;
		}

		msleep(2);
		/*
		for (j = 0; j < 120; j++) {//the maximum delay time is 12ms (100us*120)
			ret = mfc_reg_read(chip, NU1668_MTP_STATUS_REG, &read_data);
			if (ret < 0) {
				pr_err("%s: failed to mfc_reg_read (ret=%d, i=%d, j=%d)\n", __func__, ret, i, j);
				return -EINVAL;
			}

			busy = (read_data & 0x80) >> 7;
			if (busy == 0) {
				wrfail = (read_data & 0x40) >> 6;
				if (wrfail == 1) {
					pr_info("[nu1668] j=%d.......wrfail..\n", j);
					return -EINVAL;
				} else {
					break;
				}
			}
			usleep_range(100, 110);
		}
		*/
	} /* write firmware data to mtp */

	return ret;
}



bool nu1668_read_fw_version_and_checksum(struct nu1668_chg *chip, u8 *fw_info)
{
	int ret = 0;
	u8 read_data[8];

	dev_info(chip->dev, "[nu1668] [%s] \n", __func__);

	ret = nu1668_mtp_unlock(chip);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] nu1668_mtp_unlock failed!\n", __func__);
		return false;
	}

	ret = nu1668_mtp_enter_test_mode(chip);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] nu1668_mtp_enter_test_mode failed!\n", __func__);
		return false;
	}

	ret = nu1668_init_mtp_read_function(chip);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] nu1668_init_mtp_read_function failed!\n", __func__);
		return false;
	}

	msleep(20);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_0_REG, &read_data[0]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0013 reg failed!\n", __func__);
		return false;
	}	
	dev_info(g_chip->dev, "[%s] read_data0 = 0x%x \n",__func__, read_data[0]);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_1_REG, &read_data[1]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0014 reg failed!\n", __func__);
		return false;
	}	
	dev_info(g_chip->dev, "[%s] read_data1 = 0x%x \n",__func__, read_data[1]);

	ret = mfc_reg_read(chip,NU1668_MTP_DATA_2_REG,  &read_data[2]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0015 reg failed!\n", __func__);
		return false;
	}		
	dev_info(g_chip->dev, "[%s] read_data2 = 0x%x \n",__func__, read_data[2]);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_3_REG, &read_data[3]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0016 reg failed!\n", __func__);
		return false;
	}	
	dev_info(g_chip->dev, "[%s] read_data3 = 0x%x \n",__func__, read_data[3]);

	read_data[0] = 0xff & (~read_data[0]);
	read_data[1] = 0xff & (~read_data[1]);
	read_data[2] = 0xff & (~read_data[2]);
	read_data[3] = 0xff & (~read_data[3]);

	fw_info[0] = read_data[3];
	fw_info[1] = read_data[2];
	fw_info[2] = read_data[1];
	fw_info[3] = read_data[0];
	dev_info(chip->dev, "[nu1668] [%s]fw_info[0-3]-mtp_fw_ver = %x %x %x %x\n", 
				__func__, fw_info[0], fw_info[1], fw_info[2], fw_info[3]);

	msleep(20);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_0_REG, &read_data[4]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0013 reg failed!\n", __func__);
		return false;
	}		
	dev_info(g_chip->dev, "[%s] read_data4 = 0x%x \n",__func__, read_data[4]);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_1_REG, &read_data[5]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0014 reg failed!\n", __func__);
		return false;
	}
	dev_info(g_chip->dev, "[%s] read_data5 = 0x%x \n",__func__, read_data[5]);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_2_REG, &read_data[6]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0015 reg failed!\n", __func__);
		return false;
	}		
	dev_info(g_chip->dev, "[%s] read_data6 = 0x%x \n",__func__, read_data[6]);

	ret = mfc_reg_read(chip, NU1668_MTP_DATA_3_REG, &read_data[7]);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] Read NU1668_REG_0016 reg failed!\n", __func__);
		return false;
	}
	dev_info(g_chip->dev, "[%s] read_data7 = 0x%x \n",__func__, read_data[7]);

	read_data[4] = 0xff & (~read_data[4]);
	read_data[5] = 0xff & (~read_data[5]);
	read_data[6] = 0xff & (~read_data[6]);
	read_data[7] = 0xff & (~read_data[7]);

	fw_info[4] = read_data[7];
	fw_info[5] = read_data[6];
	fw_info[6] = read_data[5];
	fw_info[7] = read_data[4];
        dev_info(chip->dev, "[nu1668] [%s] fw_info[4-7]-mtp_checksum = %x %x %x %x\n", 
				__func__, fw_info[4], fw_info[5], fw_info[6], fw_info[7]);

	ret = nu1668_mtp_read_end(chip);
	if (ret < 0) {
		dev_err(chip->dev, "[nu1668] [%s] nu1668_mtp_read_end failed!\n", __func__);
		return false;
	}

	return true;
}


bool nu1668_download_fw_content(struct nu1668_chg *chip, const u8 *wdata, int size)
{
	u32 fw_data_length = 0;
	int ret;

	pr_info("[nu1668] [%s] enter\n", __func__);
	
	fw_data_length = size;

	pr_info("[nu1668] [%s] fw_data_length = %d\n", __func__, fw_data_length);

	ret = nu1668_mtp_unlock(chip);
	if (ret < 0)
		return false;


	ret = nu1668_mtp_enter_test_mode(chip);
	if (ret < 0)
		return false;


	ret = nu1668_mtp_disable_mcu(chip);
	if (ret < 0)
		return false;

	ret = nu1668_write_mtp_addr(chip);
	if (ret < 0)
		return false;

	msleep(20);	
	pr_info("[nu1668] [%s] delay 20ms\n", __func__);

	ret = nu1668_mtp_init(chip, wdata);
	if (ret < 0)
		return false;

	/*
	 * block to access regisgter map during fw update
	 * register-map is not available since SRAM is usued as buffer or bootloader
	 */
	//chip->reg_access_lock = true;

	ret = nu1668_mtp_write_data(chip, wdata, fw_data_length);
	if (ret < 0) {
		//chip->reg_access_lock = false;
		return false;
	}

	msleep(100);
	//chip->reg_access_lock = false;

	ret = nu1668_mtp_write_end(chip);
	if (ret < 0) {
		pr_info("[nu1668] [%s] nu1668_mtp_write_end failed!\n", __func__);
		return false;
	}

	return true;
}


bool nu1668_check_fw_info(struct nu1668_chg *chip, u8 *fw_info)
{
	u8 read_buf[5] = {0, };
	int ret = 0;
	u8 read_data[2] = {0, };

	pr_info("[nu1668] [%s] enter\n", __func__);

	ret = mfc_reg_read(chip, NU1668_GEN_REPORT_4_REG, &read_buf[0]);
	if (ret < 0)
		return false;
	pr_info("[nu1668] [%s] reg24 = 0x%x\n", __func__, read_buf[0]);

	ret = mfc_reg_read(chip, NU1668_GEN_REPORT_5_REG, &read_buf[1]);
	if (ret < 0)
		return false;
	pr_info("[nu1668] [%s] reg25 = 0x%x\n", __func__, read_buf[1]);

	ret = mfc_reg_read(chip, NU1668_GEN_REPORT_6_REG, &read_buf[2]);
	if (ret < 0)
		return false;
	pr_info("[nu1668] [%s] reg26 = 0x%x\n", __func__, read_buf[2]);

	ret = mfc_reg_read(chip, NU1668_GEN_REPORT_7_REG, &read_buf[3]);
	if (ret < 0)
		return false;
	pr_info("[nu1668] [%s] reg27 = 0x%x\n", __func__, read_buf[3]);

	ret = mfc_reg_read(chip, NU1668_GEN_REPORT_8_REG, &read_buf[4]);
	if (ret < 0)
		return false;
	pr_info("[nu1668] [%s] reg28 = 0x%x\n", __func__, read_buf[4]);

	//check if the fw calculate checksum is the same with content's record?
	if ((read_buf[0] != fw_info[7]) || (read_buf[1] != fw_info[6]) ||
	   (read_buf[2] != fw_info[5]) || (read_buf[3] != fw_info[4])) {
		pr_info("[nu1668] [%s] (bin file) checksum data = 0x%x 0x%x 0x%x 0x%x\n", __func__,
			fw_info[7], fw_info[6], fw_info[5], fw_info[4]);
		pr_info("[nu1668] [%s] (new) checksum data = 0x%x 0x%x 0x%x 0x%x\n", __func__,
			read_buf[0], read_buf[1], read_buf[2], read_buf[3]);
		return false;
	}

	//check if FW download is successful?
	if (read_buf[4] != 0x66)
		return false;

	//check if the FW version is equal with the content's record?
	ret = mfc_reg_read(chip, MFC_FW_MINOR_REV_L_REG, &read_data[0]);
	if (ret < 0)
		return false;

	ret = mfc_reg_read(chip, MFC_FW_MINOR_REV_H_REG, &read_data[1]);
	if (ret < 0)
		return false;


	//fw_info[3] = srcData[BIN_FILE_TOTAL_LENGTH-5];//2   read_data[1]=2
	//fw_info[2] = srcData[BIN_FILE_TOTAL_LENGTH-6];//17   read_data[0]=8
	//fw_info[1] = srcData[BIN_FILE_TOTAL_LENGTH-7];//0
	//fw_info[0] = srcData[BIN_FILE_TOTAL_LENGTH-8];//0
	if ((read_data[0] != fw_info[2]) || (read_data[1] != fw_info[3])) {
		pr_info("[nu1668] [%s] (bin file) fw_minor: 0x%x 0x%x\n", __func__, fw_info[3], fw_info[2]);
		pr_info("[nu1668] [%s] (new) fw_minor: 0x%x 0x%x\n", __func__, read_data[1], read_data[0]);
		return false;
	}

	pr_info("[nu1668] [%s] (bin file) fw_minor: 0x%x 0x%x\n", __func__, fw_info[3], fw_info[2]);
	pr_info("[nu1668] [%s] (new) fw_minor: 0x%x 0x%x\n", __func__, read_data[1], read_data[0]);

	return true;
}


static bool PgmOTPwRAM_NU1668(struct nu1668_chg *chip, unsigned short OtpAddr,
	const u8 *srcData, int srcOffs, int size)
{
	bool status = false;
	u8 fw_info[8] = {0, };
	u16 mtp_fwver_minor = 0;
	u16 bin_fwver_minor = 0;

	pr_info("[nu1668] [%s] enter\n", __func__);

	status = nu1668_read_fw_version_and_checksum(chip, &fw_info[0]);
	if (!status) {
		pr_info("nu1668_read_firmware version mtp fail!!!\n");
		return false;
	}

	pr_info("[nu1668] [%s] fw_info[0]:%d, srcData[32768-8]:%d\n", __func__, fw_info[0], srcData[BIN_FILE_TOTAL_LENGTH-8]);
	pr_info("[nu1668] [%s] fw_info[1]:%d, srcData[32768-7]:%d\n", __func__, fw_info[1], srcData[BIN_FILE_TOTAL_LENGTH-7]);
	pr_info("[nu1668] [%s] fw_info[2]:%d, srcData[32768-6]:%d\n", __func__, fw_info[2], srcData[BIN_FILE_TOTAL_LENGTH-6]);
	pr_info("[nu1668] [%s] fw_info[3]:%d, srcData[32768-5]:%d\n", __func__, fw_info[3], srcData[BIN_FILE_TOTAL_LENGTH-5]);
	pr_info("[nu1668] [%s] fw_info[4]:%d, srcData[32768-4]:%d\n", __func__, fw_info[4], srcData[BIN_FILE_TOTAL_LENGTH-4]);
	pr_info("[nu1668] [%s] fw_info[5]:%d, srcData[32768-3]:%d\n", __func__, fw_info[5], srcData[BIN_FILE_TOTAL_LENGTH-3]);
	pr_info("[nu1668] [%s] fw_info[6]:%d, srcData[32768-2]:%d\n", __func__, fw_info[6], srcData[BIN_FILE_TOTAL_LENGTH-2]);
	pr_info("[nu1668] [%s] fw_info[7]:%d, srcData[32768-1]:%d\n", __func__, fw_info[7], srcData[BIN_FILE_TOTAL_LENGTH-1]);

	pr_info("[nu1668] [%s] fw_major = 0x%02x 0x%02x, fw_minor = 0x%02x 0x%02x\n", __func__, fw_info[1], fw_info[0], fw_info[3], fw_info[2]);
	pr_info("[nu1668] [%s] mtp_checksum = 0x%x 0x%x 0x%x 0x%x\n", __func__, fw_info[4], fw_info[5], fw_info[6], fw_info[7]);

	mtp_fwver_minor = fw_info[2] | (fw_info[3] << 8);
	bin_fwver_minor = srcData[BIN_FILE_TOTAL_LENGTH-6] | (srcData[BIN_FILE_TOTAL_LENGTH-5] << 8);
	pr_info("[nu1668] [%s] mtp_fwver_minor = 0x%x; bin_fwver_minor = 0x%x\n", __func__, mtp_fwver_minor, bin_fwver_minor);

	/******Check whether the mtp fw is latest version******/
	if (!g_chip->is_force_upgrade_fw && mtp_fwver_minor != 0x20d && mtp_fwver_minor >= bin_fwver_minor && (mtp_fwver_minor>>8)<=(bin_fwver_minor>>8)) {
		pr_info("[nu1668] [%s] mtp is latest fw!!!, no need update, return\n", __func__);
		return true;
	}
	/******Check whether the mtp fw is latest version******/

	if (gpio_get_value_cansleep(chip->wl_det_gpio)) {
		pr_info("[nu1668] [%s] wls charging now, no goto update, return\n", __func__);
		return false;
	}

	pr_info("[nu1668] [%s] : nu1668_download_fw_content enter\n", __func__);

	status = nu1668_download_fw_content(chip, srcData, size);
	if (!status) {
		pr_info("[nu1668] [%s] nu1668_download_fw_content fail!!!\n", __func__);
		return false;
	}

	pr_info("[nu1668] [%s] : nu1668_download_fw_content exit\n", __func__);

	fw_info[7] = srcData[BIN_FILE_TOTAL_LENGTH-1];
	fw_info[6] = srcData[BIN_FILE_TOTAL_LENGTH-2];
	fw_info[5] = srcData[BIN_FILE_TOTAL_LENGTH-3];
	fw_info[4] = srcData[BIN_FILE_TOTAL_LENGTH-4];
	fw_info[3] = srcData[BIN_FILE_TOTAL_LENGTH-5];
	fw_info[2] = srcData[BIN_FILE_TOTAL_LENGTH-6];
	fw_info[1] = srcData[BIN_FILE_TOTAL_LENGTH-7];
	fw_info[0] = srcData[BIN_FILE_TOTAL_LENGTH-8];

	pr_info("[nu1668] [%s]---------------------\n", __func__);

	msleep(1000);

	status = nu1668_check_fw_info(chip, &fw_info[0]);
	if (!status) {
		pr_info("[nu1668] [%s] nu1668_check_fw_info fail!!!\n", __func__);
		return false;
	}

	return true;
}


static void nu1668_wireless_work(struct work_struct *work)
{
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wireless_work.work);

	mutex_lock(&chip->wireless_chg_lock);

	dev_info(chip->dev, "[nu1668] [%s] \n", __func__);

	msleep(10);

	schedule_delayed_work(&chip->wireless_work, msecs_to_jiffies(2000));

	mutex_unlock(&chip->wireless_chg_lock);

	return;
}

static int nu1668_wait_update_fw_without_usb_connect_ktf(void *data)
{
	int ret = 0;
	union power_supply_propval usb_val;
	union power_supply_propval input_suspend_val;
	struct nu1668_chg *chip = (struct nu1668_chg *)data;

    while (!kthread_should_stop() && !g_chip->is_force_upgrade_fw) {

		if(!chip->usb_psy) {
			chip->usb_psy = power_supply_get_by_name("usb");
			if(!chip->usb_psy) {
				dev_err(chip->dev, "%s fail to get usb psy, return\n", __func__);
				break;
			}
		}

		ret = power_supply_get_property(chip->usb_psy,
					POWER_SUPPLY_PROP_INPUT_SUSPEND, &input_suspend_val);
		if (ret != 0) {
			dev_err(chip->dev, "%s Failed to get usb POWER_SUPPLY_PROP_INPUT_SUSPEND\n", __func__);
			break;
		}
		if (input_suspend_val.intval) {
			dev_info(chip->dev, "%s input_suspend_val = 1, the aging test is doing, exit\n", __func__);
			break;
		}

		ret = power_supply_get_property(chip->usb_psy,
					POWER_SUPPLY_PROP_ONLINE, &usb_val);
		if (ret != 0) {
			dev_err(chip->dev, "%s Failed to get usb POWER_SUPPLY_PROP_ONLINE\n", __func__);
			break;
		}
		if (usb_val.intval) {
			dev_info(chip->dev, "%s charger is connect, no do wls fw update, sleep 10s\n", __func__);
			msleep(10*1000);
		} else {
			dev_info(chip->dev, "%s charger is disconnect, goto update nu1668 fw\n", __func__);
			schedule_delayed_work(&chip->wpc_fw_update_work, 0);
			break;
		}
    }
	dev_info(chip->dev, "%s exit\n", __func__);
    return 0;
}

extern void set_wireless_devices_info_nu1668(const char *wireless_info);
void config_wireless_devices_info_nu1668(struct nu1668_chg *chip)
{
	int ver_minor = 0x00;
	char nu1668_info[32] = {'\0'};

	ver_minor = nu1668_get_firmware_version(chip);
	sprintf(nu1668_info, "fuda_nu1668_v%04x", ver_minor);
	set_wireless_devices_info_nu1668(nu1668_info);
}

#define CDN_DP_FIRMWARE		"fuda_nu1668_240611_ver_0109.bin"
static void nu1668_wpc_fw_update_work(struct work_struct *work)
{
	const char *fw_path = CDN_DP_FIRMWARE;
	int ret = 0;
	bool status = false;
	int fw_size;
	static int is_fail = 0;
	static int update_times = 0;
	union power_supply_propval usb_val;
	union power_supply_propval uval = {0, };
	union power_supply_propval input_suspend_val = {0, };
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wpc_fw_update_work.work);

	if(!chip->usb_psy) {
		chip->usb_psy = power_supply_get_by_name("usb");
		if(!chip->usb_psy) {
			dev_err(chip->dev, "%s fail to get usb psy, return\n", __func__);
			return;
		}
	}

	if(!chip->wip_psy) {
		chip->wip_psy = power_supply_get_by_name("wireless");
		if(!chip->wip_psy) {
			dev_err(chip->dev, "%s fail to get wireless psy\n", __func__);
			return;
		}
	}

	ret = power_supply_get_property(chip->usb_psy,
				POWER_SUPPLY_PROP_ONLINE, &usb_val);
	if (ret != 0) {
		dev_err(chip->dev, "%s Failed to get usb POWER_SUPPLY_PROP_ONLINE\n", __func__);
		return;
	}

	ret = power_supply_get_property(chip->usb_psy,
				POWER_SUPPLY_PROP_INPUT_SUSPEND, &input_suspend_val);
	if (ret != 0) {
		dev_err(chip->dev, "%s Failed to get usb POWER_SUPPLY_PROP_INPUT_SUSPEND\n", __func__);
		return;
	}

	// indicate the aging test is doing, don't goto update fw by hyangde
	if (input_suspend_val.intval == 1) {
		dev_err(chip->dev, "%s input_suspend_val = 1, the aging test is doing, exit\n", __func__);
		return;
	}

	if (usb_val.intval && !g_chip->is_force_upgrade_fw) {
		struct task_struct *thread;
		thread = kthread_run(nu1668_wait_update_fw_without_usb_connect_ktf, (void *)chip, "nu1668_wait_update_fw_without_usb");
		if (IS_ERR(thread)) {
			dev_err(chip->dev, "%s Failed to create nu1668_wait_update_fw_without_usb_connect_ktf kernel thread:%d\n", __func__, PTR_ERR(thread));
			return;
		}
		dev_info(chip->dev, "%s charger is connect, no do wls fw update, return\n", __func__);
		return;
	}


	mutex_lock(&chip->wireless_chg_fw_update_lock);

	nu1668_vout_enable(1);
	chip->is_update_fw = true;
	// 2. turn on boost en
	uval.intval = 1;
	ret = power_supply_set_property(chip->wip_psy, POWER_SUPPLY_PROP_WIRELESS_BOOST_EN, &uval);
	if (ret) {
		dev_info(chip->dev, "%s: wireless_boost_en_on_off %d fail\n", __func__, uval.intval);
		return;
	} else {
		dev_info(chip->dev, "%s: wireless_boost_en_on_off %d success\n", __func__, uval.intval);
	}

	fw_path = CDN_DP_FIRMWARE;

	pm_stay_awake(chip->dev);
	disable_irq_nosync(chip->client->irq);

	pr_err("%s: before request firmware %s (%d)\n", __func__, fw_path, ret);

	ret = request_firmware(&chip->firm_data_bin, fw_path, &chip->client->dev);
	if (ret < 0) {
		pr_err("%s: failed to request firmware %s (%d)\n", __func__, fw_path, ret);
		nu1668_vout_enable(0);
		// 2. turn off boost en
		uval.intval = 0;
		ret = power_supply_set_property(chip->wip_psy, POWER_SUPPLY_PROP_WIRELESS_BOOST_EN, &uval);
		if (ret) {
			dev_info(chip->dev, "%s: wireless_boost_en_on_off %d fail\n", __func__, uval.intval);
			return;
		} else {
			dev_info(chip->dev, "%s: wireless_boost_en_on_off %d success\n", __func__, uval.intval);
		}
		is_fail = 0;
		update_times = 0;
		chip->is_update_fw = false;
		enable_irq(chip->client->irq);
		pm_relax(chip->dev);
		mutex_unlock(&chip->wireless_chg_fw_update_lock);
		return;
	}
	fw_size = (int)chip->firm_data_bin->size;

	dev_info(chip->dev, "[nu1668] [%s] Firmware Update begin..fw_size=%d \n", __func__, fw_size);

	status = PgmOTPwRAM_NU1668(chip, 0, chip->firm_data_bin->data, 0, fw_size); 	
	//status = PgmOTPwRAM_NU1668(chip, 0, nu1668_fw_data, 0, 32768); 
	if (!status) {
		dev_err(chip->dev, "[nu1668] [%s] Firmware Update failed! Please try again!\n", __func__);
		is_fail = 1;
		if (update_times >= 2) {
			dev_err(chip->dev, "[nu1668] [%s] Firmware Update %d times failed!\n", __func__, update_times+1);
		}
	} else {
		dev_info(chip->dev, "[nu1668] [%s] Firmware Update Success!!! \n", __func__);
		is_fail = 0;
		update_times = 0;
	}

	config_wireless_devices_info_nu1668(g_chip);

	nu1668_vout_enable(0);
	// 2. turn off boost en
	uval.intval = 0;
	ret = power_supply_set_property(chip->wip_psy, POWER_SUPPLY_PROP_WIRELESS_BOOST_EN, &uval);
	if (ret) {
		dev_info(chip->dev, "%s: wireless_boost_en_on_off %d fail\n", __func__, uval.intval);
		return;
	} else {
		dev_info(chip->dev, "%s: wireless_boost_en_on_off %d success\n", __func__, uval.intval);
	}
	pm_relax(chip->dev);
	mutex_unlock(&chip->wireless_chg_fw_update_lock);

	if (is_fail && (++update_times < 3)) {
		dev_info(chip->dev, "[nu1668] [%s] Firmware re Update %03d times\n", __func__, update_times);
		schedule_delayed_work(&chip->wpc_fw_update_work, msecs_to_jiffies(10*1000));
	}
	chip->is_update_fw = false;
	enable_irq(chip->client->irq);

	return;
}

#define MFC_STAT_L_TXCONFLICT_SHIFT				1
#define MFC_CMD_CLEAR_INT_SHIFT					5
#define MFC_INTA_L_TXCONFLICT_MASK				(1 << MFC_STAT_L_TXCONFLICT_SHIFT)
#define MFC_STAT_L_TXCONFLICT_MASK				(1 << MFC_STAT_L_TXCONFLICT_SHIFT)
#define MFC_CMD_CLEAR_INT_MASK					(1 << MFC_CMD_CLEAR_INT_SHIFT)

#define MFC_INTA_H_TX_OCP_SHIFT					6
#define MFC_INTA_H_TX_OCP_MASK					(1 << MFC_INTA_H_TX_OCP_SHIFT)

#define MFC_INTA_H_TX_MODE_RX_NOT_DET			5
#define MFC_INTA_H_TX_MODE_RX_NOT_DET_MASK		(1 << MFC_INTA_H_TX_MODE_RX_NOT_DET)

#define MFC_INTA_L_OP_MODE_SHIFT				5
#define MFC_INTA_L_OP_MODE_MASK					(1 << MFC_INTA_L_OP_MODE_SHIFT)

static void nu1668_wireless_int_work(struct work_struct *work)
{
	int ret;
	u8 irq_src_l = 0, irq_src_h = 0, irq_src1_l = 0, irq_src1_h = 0;
	u8 status_l = 0, status_h = 0, status1_l = 0, status1_h = 0;
	union power_supply_propval uval = {0, };

	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wireless_int_work.work);

	mutex_lock(&chip->wireless_chg_int_lock);

	dev_info(chip->dev, "enter int.....\n");

	ret = mfc_reg_read(chip, MFC_INT_A_L_REG, &irq_src_l);//1270
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_INT_A_L_REG: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_INT_A_H_REG, &irq_src_h);//1271
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_INT_A_H_REG: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_INT_A_L_REG1, &irq_src1_l);//1272
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_INT_A_L_REG1: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_INT_A_H_REG1, &irq_src1_h);//1273
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_INT_A_H_REG1: %d\n", __func__, ret);
		goto INT_END;
	}

	ret = mfc_reg_read(chip, MFC_STATUS_L_REG, &status_l);//1274
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_STATUS_L_REG: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_STATUS_H_REG, &status_h);//1275
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_STATUS_H_REG: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_STATUS_L_REG1, &status1_l);//1276
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_STATUS_L_REG1: %d\n", __func__, ret);
		goto INT_END;
	}
	ret = mfc_reg_read(chip, MFC_STATUS_H_REG1, &status1_h);//1277
	if (ret < 0) {
		dev_err(chip->dev, "%s: failed to read MFC_STATUS_H_REG1: %d\n", __func__, ret);
		goto INT_END;
	}
 
#if 1
	dev_info(chip->dev, "%s: interrupt source(0x%x), status(0x%x), source1(0x%x), status1(0x%x)\n",
			__func__, irq_src_h << 8 | irq_src_l, status_h << 8 | status_l,
			irq_src1_h << 8 | irq_src1_l, status1_h << 8 | status1_l);
#endif

	if (irq_src_l & MFC_INTA_L_TXCONFLICT_MASK) {
		dev_info(chip->dev, "%s tx mode: TXCONFLICT IRQ !\n", __func__);
		if (chip->is_tx_mode && (status_l & MFC_STAT_L_TXCONFLICT_MASK)) {
			//value.intval = BATT_TX_EVENT_WIRELESS_TX_ETC;
			dev_info(chip->dev, "%s tx mode: TXCONFLICT IRQ 222!\n", __func__);
			dev_info(chip->dev, "%s path = %s\n", __func__, kobject_get_path(&chip->dev->kobj, GFP_KERNEL));
			chip->envp[0] = "WLS_NEED_OFF=TRUE";
			chip->envp[1] = "NULL";
			kobject_uevent_env(&chip->dev->kobj, KOBJ_CHANGE, chip->envp);
			spin_lock(&chip->sp_lock);
			// leave it to app to config is_tx_mode
			//chip->is_tx_mode = false;
			chip->have_conflict_irq_flag = true;
			spin_unlock(&chip->sp_lock);
		}
	}

	if (chip->is_tx_mode && (irq_src_h & MFC_INTA_H_TX_OCP_MASK)) {
		dev_info(chip->dev, "%s: TX Over Current IRQ !\n", __func__);
		dev_info(chip->dev, "%s path = %s\n", __func__, kobject_get_path(&chip->dev->kobj, GFP_KERNEL));
		chip->envp[0] = "WLS_NEED_OFF=TRUE";
		chip->envp[1] = "NULL";
		kobject_uevent_env(&chip->dev->kobj, KOBJ_CHANGE, chip->envp);
		spin_lock(&chip->sp_lock);
		// leave it to app to config is_tx_mode
		//chip->is_tx_mode = false;
		chip->have_conflict_irq_flag = true;
		spin_unlock(&chip->sp_lock);
	}

	// add by hyangde for 2min timeout for tx idle
	if (!chip->is_update_fw) {
		if (irq_src_h & MFC_INTA_H_TX_MODE_RX_NOT_DET_MASK) {
			dev_info(chip->dev, "%s: tx mode enabled, receiver not detected irq!\n", __func__);
			// 1. disable nu1668 tx reg
			set_wls_tx_mode(0);
			if(!chip->wip_psy) {
				chip->wip_psy = power_supply_get_by_name("wireless");
				if(!chip->wip_psy) {
					dev_err(chip->dev, "%s fail to get wireless psy\n", __func__);
					goto INT_END;
				}
			}
			// 2. turn off boost en
			uval.intval = 0;
			ret = power_supply_set_property(chip->wip_psy, POWER_SUPPLY_PROP_WIRELESS_BOOST_EN, &uval);
			if (ret) {
				dev_info(chip->dev, "%s: wireless_boost_en_on_off %d fail\n", __func__, uval.intval);
				goto INT_END;
			} else {
				dev_info(chip->dev, "%s: wireless_boost_en_on_off %d success\n", __func__, uval.intval);
			}
		}
	}

	// add by hyangde to send completion to read op mode
	if (irq_src_l & MFC_INTA_L_OP_MODE_MASK) {
		dev_info(chip->dev, "%s: MODE CHANGE IRQ !\n", __func__);
		if (gpio_get_value(chip->wl_det_gpio)) {
			// goto read wls sys op mode (bpp epp)
			chip->temp_count = 1;
			schedule_delayed_work(&chip->rx_sys_op_mode_read_work, msecs_to_jiffies(1*100));
		}
	}

	//////////////////////////////////////////////////////////////////////////////////
INT_END:
	//clear int
	ret = mfc_reg_write(chip, MFC_INT_A_CLEAR_L_REG, irq_src_l);
	ret = mfc_reg_write(chip, MFC_INT_A_CLEAR_H_REG, irq_src_h);
	ret = mfc_reg_write(chip, MFC_INT_A_CLEAR_L_REG1, irq_src1_l);
	ret = mfc_reg_write(chip, MFC_INT_A_CLEAR_H_REG1, irq_src1_h);
	mfc_set_cmd_l_reg(chip, MFC_CMD_CLEAR_INT_MASK, MFC_CMD_CLEAR_INT_MASK);
	ret = mfc_reg_read(chip, MFC_STATUS_L_REG, &status_l);
	ret = mfc_reg_read(chip, MFC_STATUS_H_REG, &status_h);
	ret = mfc_reg_read(chip, MFC_STATUS_L_REG1, &status1_l);
	ret = mfc_reg_read(chip, MFC_STATUS_H_REG1, &status1_h);
	dev_info(chip->dev, "%s: status after clear irq, status(0x%x) status1(0x%x)\n", __func__, status_h << 8 | status_l, status1_h << 8 | status1_l);


	enable_irq(chip->client->irq);
	//dev_info(chip->dev, "exit int.....\n");

	mutex_unlock(&chip->wireless_chg_int_lock);

	return;
}

static void nu1668_wireless_tx_reg_monitor_work(struct work_struct *work)
{
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wireless_tx_reg_monitor_work.work);

	dev_info(chip->dev, "%s enter, is_tx_mode = %d\n", __func__, g_chip->is_tx_mode);

	while (1) {
		if (g_chip->is_tx_mode && !(g_chip->is_update_fw)) {
			reconfig_wls_tx_mode();
			// when otg insert, notify app to turn off wls reverse switch by hyangde
			if (nu1668_get_adc(chip, MFC_ADC_VOUT) == 0) {
				dev_info(chip->dev, "%s is_tx_mode = %d, vout == 0, wl_en is disable, goto turn off wls reverse switch\n",
									__func__, chip->is_tx_mode);
				dev_info(chip->dev, "%s path = %s\n", __func__, kobject_get_path(&chip->dev->kobj, GFP_KERNEL));
				chip->envp[0] = "WLS_NEED_OFF=TRUE";
				chip->envp[1] = "NULL";
				kobject_uevent_env(&chip->dev->kobj, KOBJ_CHANGE, chip->envp);
			}
		}
		msleep(3000);
	}
}

static void nu1668_wireless_read_tx_reg_work(struct work_struct *work)
{
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wireless_read_tx_reg_work.work);

	dev_info(chip->dev, "%s enter, is_tx_mode = %d\n", __func__, g_chip->is_tx_mode);

	if (g_chip->is_tx_mode) {
		reconfig_wls_tx_mode();
	}
}

static void nu1668_rx_current_step_config_work(struct work_struct *work)
{
	int rc = 0;
	union power_supply_propval uval = {0, };
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, rx_current_step_config_work.work);

	mutex_lock(&chip->wireless_chg_current_step_lock);
	dev_err(chip->dev, "%s enter\n", __func__);

	if (chip->target_current == 0) {
		dev_info(chip->dev, "%s target_current = 0, return\n", __func__);
		mutex_unlock(&chip->wireless_chg_current_step_lock);
		return;
	}

	if(!chip->wip_psy) {
		chip->wip_psy = power_supply_get_by_name("wireless");
		if(!chip->wip_psy) {
			dev_err(chip->dev, "%s fail to get wireless psy, return\n", __func__);
			return;
		}
	}

	if(!chip->bat_psy) {
		chip->bat_psy = power_supply_get_by_name("battery");
		if(!chip->bat_psy) {
			dev_err(chip->dev, "%s fail to get battery psy, return\n", __func__);
			return;
		}
	}

	uval.intval = wls_current_one_step * chip->temp_count;
	dev_info(chip->dev, "[nu1668] [%s] current input set : %d mA\n", __func__, uval.intval);

	if(chip->wip_psy != NULL) {
		rc = power_supply_set_property(chip->wip_psy, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, &uval);
		if (rc < 0) {
	  		dev_err(chip->dev,"%s set input current limit fail rc = %d\n", __func__, rc);
			mutex_unlock(&chip->wireless_chg_current_step_lock);
			return;
		}
	}

	if (chip->temp_count == chip->step_count) {
		if(!chip->wip_psy)
			power_supply_changed(chip->wip_psy);
		if(!chip->bat_psy)
			power_supply_changed(chip->bat_psy);
		dev_info(chip->dev, "[nu1668] [%s] Target power has been reached,cancel_delayed_work and power_supply_changed\n", __func__);
	} else {
		chip->temp_count += 1;
		schedule_delayed_work(&chip->rx_current_step_config_work, msecs_to_jiffies(200));
	}
	mutex_unlock(&chip->wireless_chg_current_step_lock);

}

static void nu1668_rx_sys_op_mode_read_work(struct work_struct *work)
{
	int rc = 0;
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, rx_sys_op_mode_read_work.work);

	dev_err(chip->dev, "%s enter\n", __func__);
	rc = nu1668_get_sys_op_Mode(chip);
	if (rc < 0) {
		dev_err(chip->dev, "%s fail, times = %d\n", __func__, chip->read_sys_op_mode_retry_time++);
		if (chip->read_sys_op_mode_retry_time == 2) {
			chip->read_sys_op_mode_retry_time = 0;
			return;
		}
		schedule_delayed_work(&chip->rx_sys_op_mode_read_work, msecs_to_jiffies(1000));
	} else {
		// after read sys op mode succ, goto rx_current_step_config_work
		schedule_delayed_work(&chip->rx_current_step_config_work, 0);
		chip->read_sys_op_mode_retry_time = 0;
	}
}

static void nu1668_wireless_det_work(struct work_struct *work)
{
	struct nu1668_chg *chip = container_of(work, struct nu1668_chg, wireless_det_work.work);
	chip->is_wl_det = gpio_get_value_cansleep(chip->wl_det_gpio);

	dev_err(chip->dev, "%s wls_det = %d   \n", __func__, chip->is_wl_det);

	if(!chip->wip_psy) {
		chip->wip_psy = power_supply_get_by_name("wireless");
		if(!chip->wip_psy) {
			dev_err(chip->dev, "%s fail to get wireless psy, return\n", __func__);
			enable_irq(chip->wl_det_gpio_irq);
			return;
		}
	}

	if(!chip->bat_psy) {
		chip->bat_psy = power_supply_get_by_name("battery");
		if(!chip->bat_psy) {
			dev_err(chip->dev, "%s fail to get battery psy, return\n", __func__);
			enable_irq(chip->wl_det_gpio_irq);
			return;
		}
	}
	
	if(chip->wip_psy != NULL)
		power_supply_changed(chip->wip_psy);
	if(chip->bat_psy != NULL)
		power_supply_changed(chip->bat_psy);

	if (!chip->is_wl_det) {
		if (delayed_work_pending(&chip->rx_sys_op_mode_read_work)) {
			dev_info(chip->dev, "%s rx_sys_op_mode_read_work is work pending, cancel work...\n", __func__);
			cancel_delayed_work_sync(&chip->rx_sys_op_mode_read_work);
			chip->read_sys_op_mode_retry_time = 0;
		}
	}

	enable_irq(chip->wl_det_gpio_irq);
}

static irqreturn_t nu1668_chg_stat_handler(int irq, void *dev_id)
{
	struct nu1668_chg *chip = dev_id;

	disable_irq_nosync(chip->client->irq);
	schedule_delayed_work(&chip->wireless_int_work, 0);

	return IRQ_HANDLED;
}

static irqreturn_t nu1668_chg_det_handler(int irq, void *dev_id)
{
	struct nu1668_chg *chip = dev_id;

	disable_irq_nosync(chip->wl_det_gpio_irq);
	schedule_delayed_work(&chip->wireless_det_work, 0);

	return IRQ_HANDLED;
}

static int nu1668_parse_dt(struct nu1668_chg *chip)
{
	struct device_node *node = chip->dev->of_node;

	if (!node) {
		dev_err(chip->dev, "[nu1668] [%s] No DT data Failing Probe\n", __func__);
		return -EINVAL;
	}

	chip->irq_gpio = of_get_named_gpio(node, "rx,irq_gpio", 0);
	if (!gpio_is_valid(chip->irq_gpio)) {
		dev_err(chip->dev, "[nu1668] [%s] fail_irq_gpio %d\n", __func__, chip->irq_gpio);
		return -EINVAL;
	}

	chip->wl_txon_gpio= of_get_named_gpio(node, "WL_TXON-gpio", 0);
	if (!gpio_is_valid(chip->wl_txon_gpio)) {
		dev_err(chip->dev, "[nu1668] [%s] fail_wl_txon_gpio %d\n", __func__, chip->wl_txon_gpio);
		return -EINVAL;
	}

	chip->wl_det_gpio= of_get_named_gpio(node, "WL_DET-gpio", 0);
	if (!gpio_is_valid(chip->wl_det_gpio)) {
		dev_err(chip->dev, "[nu1668] [%s] wl_det_gpio %d\n", __func__, chip->wl_det_gpio);
		return -EINVAL;
	}

	return 0;
}


static int nu1668_gpio_init(struct nu1668_chg *chip)
{
	int ret = 0;	

	if (gpio_is_valid(chip->irq_gpio)) {
		gpio_direction_input(chip->irq_gpio);
		chip->client->irq=gpio_to_irq(chip->irq_gpio);
		if (chip->client->irq < 0) {
			dev_err(chip->dev, "[nu1668] [%s] gpio_to_irq Fail! \n", __func__);
			goto fail_irq_gpio;
		}
	} else {
		dev_err(chip->dev, "%s: irq gpio not provided\n", __func__);
		goto fail_irq_gpio;
	}

	if (gpio_is_valid(chip->wl_txon_gpio)) {
		ret = gpio_request(chip->wl_txon_gpio, "vdd_boots_en");
		if (ret < 0) {
			dev_err(chip->dev, "[nu1668] [%s] wl_txon_gpio gpio request Fail! \n", __func__);
			goto fail_irq_gpio;
		}
		gpio_direction_output(chip->wl_txon_gpio, 0);
		dev_err(chip->dev, "[nu1668] [%s] wl_txon_gpio gpio set to low default! \n", __func__);
	} else {
		dev_err(chip->dev, "%s: wl_txon gpio not provided\n", __func__);
		goto fail_irq_gpio;
	}

	if (gpio_is_valid(chip->wl_det_gpio)) {
		ret = gpio_request(chip->wl_det_gpio, "wl_det_gpio");
		if (ret < 0) {
			dev_err(chip->dev, "[nu1668] [%s] wl_det_gpio gpio request Fail! \n", __func__);
			goto fail_irq_gpio;
		}
		gpio_direction_input(chip->wl_det_gpio);
		chip->wl_det_gpio_irq = gpio_to_irq(chip->wl_det_gpio);
		if (chip->wl_det_gpio_irq < 0) {
			dev_err(chip->dev, "[nu1668] [%s] wl_det_gpio gpio_to_irq Fail! \n", __func__);
			goto fail_irq_gpio;
		}
		dev_err(chip->dev, "[nu1668] [%s] wl_det_gpio gpio request input success! \n", __func__);
	} else {
		dev_err(chip->dev, "%s: wl_det_gpio gpio not provided\n", __func__);
		goto fail_irq_gpio;
	}

	return ret;


fail_irq_gpio:
	if (gpio_is_valid(chip->irq_gpio))
		gpio_free(chip->irq_gpio);
    if (gpio_is_valid(chip->wl_txon_gpio))
		gpio_free(chip->wl_txon_gpio);
	if (gpio_is_valid(chip->wl_det_gpio))
		gpio_free(chip->wl_det_gpio);
	return -1;
}

static ssize_t chip_vrect_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	unsigned int vrect = 0;

	vrect = nu1668_get_adc(g_chip, MFC_ADC_VRECT);
	return sprintf(buf, "nu1668 Vrect : %d mV\n", vrect);
}

static ssize_t chip_vout_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	unsigned int vout = 0;
	vout = nu1668_get_adc(g_chip, MFC_ADC_VOUT);
	return sprintf(buf, "nu1668 Vout : %d mV\n", vout);
}

static ssize_t chip_iout_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	unsigned int iout = 0;
	iout = nu1668_get_adc(g_chip, MFC_ADC_RX_IOUT);
	return sprintf(buf, "nu1668 Iout: %d mA\n", iout);
}

static ssize_t chip_start_tx_mode_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf,
		size_t count)
{
	ssize_t index;
	u8 ret = 0;
	u8 temp = 0;

	index = (ssize_t)simple_strtoul(buf, NULL, 10);
	dev_info(g_chip->dev, "[nu1668] [%s] nu1668_tx_start: index = %d\n",
							__func__, index);
	if (index == 0) {
		spin_lock(&g_chip->sp_lock);
		g_chip->is_tx_mode = false;
		spin_unlock(&g_chip->sp_lock);
		gpio_direction_output(g_chip->wl_txon_gpio, 0);
		dev_info(g_chip->dev, "[nu1668] [%s] nu1668_tx_start: EXIT TX MODE\n",
							__func__);
	} else if (index == 1) {

		gpio_direction_output(g_chip->wl_txon_gpio, 1);
		msleep(10);

		if(nu1668_check_i2c_error(g_chip))
		{
			ret = mfc_reg_write(g_chip, MFC_TX_MODE_EANBLE_REG, 0X03);

			if (ret < 0) {
				dev_err(g_chip->dev, "[nu1668] [%s] Write 0x0000 reg failed!\n", __func__);
				return -EINVAL;
			} else {
				ret = mfc_reg_read(g_chip, MFC_TX_MODE_EANBLE_REG, &temp);
				spin_lock(&g_chip->sp_lock);
				g_chip->is_tx_mode = true;
				spin_unlock(&g_chip->sp_lock);
				dev_err(g_chip->dev, "[nu1668] [%s] read 0x1255 reg :0x%x\n", __func__,temp);
			}

		}  else {

			dev_info(g_chip->dev, "[nu1668] [%s] nu1668_tx_start: II2 error\n",
							__func__);
		}
	}

	return count;
}

static ssize_t chip_start_tx_mode_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	u8 temp = 0;
	mfc_reg_read(g_chip, MFC_TX_MODE_EANBLE_REG, &temp);

	return sprintf(buf, "chip_tx_mode : 0x%x, 0x1255:0x%02x, det_gpio:%d\n", g_chip->is_tx_mode, temp, gpio_get_value_cansleep(g_chip->wl_det_gpio));
}

void set_wls_tx_mode(bool index)
{
	u8 ret = 0;
	u8 temp = 0;

	if (index == false) {
		spin_lock(&g_chip->sp_lock);
		g_chip->is_tx_mode = false;
		spin_unlock(&g_chip->sp_lock);
		gpio_direction_output(g_chip->wl_txon_gpio, 0);
		dev_info(g_chip->dev, "[nu1668] [%s] nu1668_tx_start: EXIT TX MODE\n",
							__func__);
	} else if (index == true) {

		gpio_direction_output(g_chip->wl_txon_gpio, 1);
		msleep(10);

		if(nu1668_check_i2c_error(g_chip))
		{
			ret = mfc_reg_write(g_chip, MFC_TX_MODE_EANBLE_REG, 0X03);

			if (ret < 0) {
				dev_err(g_chip->dev, "[nu1668] [%s] Write 0x0000 reg failed!\n", __func__);
			} else {
				ret = mfc_reg_read(g_chip, MFC_TX_MODE_EANBLE_REG, &temp);
				spin_lock(&g_chip->sp_lock);
				g_chip->is_tx_mode = true;
				spin_unlock(&g_chip->sp_lock);
				dev_err(g_chip->dev, "[nu1668] [%s] read 0x1255 reg :0x%x\n", __func__,temp);
			}

			if (g_chip->is_tx_mode && g_chip->have_conflict_irq_flag) {
				schedule_delayed_work(&g_chip->wireless_read_tx_reg_work, msecs_to_jiffies(1*100));
				g_chip->have_conflict_irq_flag = false;
			}
	
		}  else {

			dev_info(g_chip->dev, "[nu1668] [%s] nu1668_tx_start: II2 error\n",
							__func__);
		}
	}

}
EXPORT_SYMBOL(set_wls_tx_mode);

u8 get_wls_tx_mode(void)
{
	bool  val = 0;
	spin_lock(&g_chip->sp_lock);
	val = g_chip->is_tx_mode;
	spin_unlock(&g_chip->sp_lock);
	return val;
}
EXPORT_SYMBOL(get_wls_tx_mode);

void reconfig_wls_tx_mode(void)
{
	u8 ret = 0;
	u8 temp = 0;


	msleep(10);

	if(!gpio_get_value(g_chip->wl_txon_gpio))
		nu1668_vout_enable(1);

	ret = mfc_reg_read(g_chip, MFC_TX_MODE_EANBLE_REG, &temp);

	if(temp != 0x3)
	{
		ret = mfc_reg_write(g_chip, MFC_TX_MODE_EANBLE_REG, 0X03);

		if (ret < 0) {
			dev_err(g_chip->dev, "[nu1668] [%s] Write 0x1255 reg failed!\n", __func__);
		} else {
			ret = mfc_reg_read(g_chip, MFC_TX_MODE_EANBLE_REG, &temp);
			spin_lock(&g_chip->sp_lock);
			g_chip->is_tx_mode = true;
			spin_unlock(&g_chip->sp_lock);
			dev_err(g_chip->dev, "%s: called by (%ps)\n", __func__, __builtin_return_address(0));
			dev_err(g_chip->dev, "[nu1668] [%s] read 0x1255 reg :0x%x  re-enable nu1668 TX mode\n", __func__,temp);
		}
	}

}
EXPORT_SYMBOL(reconfig_wls_tx_mode);

static ssize_t chip_vout_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf,
		size_t count)
{
	int index;

	nu1668_vout_enable(1);

	index = (int)simple_strtoul(buf, NULL, 10);
	dev_info(g_chip->dev, "[nu1668] [%s] Set output_voltage = %d\n",
							__func__, index);
	nu1668_set_vout(g_chip, index);

	nu1668_vout_enable(0);

	return count;
}

static ssize_t chip_debug_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int i;
 	u8 read_buf[100];
	u8 ret = 0;

	nu1668_vout_enable(1);

	nu1668_get_firmware_version(g_chip);
	nu1668_get_adc(g_chip, MFC_ADC_VOUT);
	nu1668_get_adc(g_chip, MFC_ADC_RX_IOUT);
	nu1668_get_adc(g_chip, MFC_ADC_VRECT);
	msleep(100);
	nu1668_check_i2c_error(g_chip);

	nu1668_get_chip_id(g_chip);
	nu1668_get_sys_op_Mode(g_chip);

	ret = mfc_reg_multi_read(g_chip, 0x1200, read_buf, 10);
	for(i=0;i<100;i++)
	{
		dev_info(g_chip->dev, "[nu1668] [%s] ------0x%x, 0x%x \n", __func__, i, read_buf[i]);
	}


	nu1668_vout_enable(0);
	return sprintf(buf, "chip_debug : 0x%x \n", ret);
}

static ssize_t chip_debug_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf,
		size_t count)
{
	int index = 0;

	index = (int)simple_strtoul(buf, NULL, 10);

	dev_err(g_chip->dev, "index = %d \n", index);

	if(index == 0) {
		//cancel_delayed_work_sync(&g_chip->wireless_work);
		cancel_delayed_work_sync(&g_chip->wpc_fw_update_work);
		g_chip->is_force_upgrade_fw = false;
	}
	else if (index == 1) {
		//schedule_delayed_work(&g_chip->wireless_work, 0);
		g_chip->is_force_upgrade_fw = true;
		schedule_delayed_work(&g_chip->wpc_fw_update_work, 0);
	} 
	else if (index == 2) {
		nu1668_vout_enable(1);
		nu1668_set_vout(g_chip, MFC_VOUT_9V);
		nu1668_vout_enable(0);
	}
	else if (index == 3) {
		nu1668_vout_enable(1);
		nu1668_LOD_enable(g_chip, true);
		nu1668_vout_enable(0);
	}  
	else if (index == 4) {
		nu1668_vout_enable(1);
		nu1668_LOD_enable(g_chip, false);
		nu1668_vout_enable(0);
	}    
	else {
		
	}

	return count;
}

static ssize_t chip_gpio_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int ret = 0;

	if (gpio_is_valid(g_chip->wl_txon_gpio)) {
		ret = gpio_get_value(g_chip->wl_txon_gpio);
	} else {
		dev_err(g_chip->dev, "%s gpio valid fail\n", __func__);
		ret = -1;
	}

	return sprintf(buf, "chip_gpio : 0x%x \n", ret);
}

static ssize_t chip_gpio_store(struct device *dev,
		struct device_attribute *attr,
		const char *buf,
		size_t count)
{
	int index = 0;

	index = (int)simple_strtoul(buf, NULL, 10);
	dev_err(g_chip->dev, "index = %d \n", index);

	if (index == 0) {
		gpio_direction_output(g_chip->wl_txon_gpio, 0);
		dev_err(g_chip->dev, "%s set wl_txon_gpio 0\n", __func__);
	} else if (index == 1) {
		gpio_direction_output(g_chip->wl_txon_gpio, 1);
		dev_err(g_chip->dev, "%s set wl_txon_gpio 1\n", __func__);
	}

	return count;
}

static ssize_t chip_version_show(struct device *dev,
		struct device_attribute *attr,
		char *buf)
{
	int version = 0;

	nu1668_vout_enable(1);

	version = nu1668_get_firmware_version(g_chip);
	g_fw_l = version & 0xff;
	g_fw_h = (version>>8) & 0xff;

	nu1668_vout_enable(0);

	return scnprintf(buf, PAGE_SIZE, "g_fw_l=V%02x, g_fw_h=V%02x \n",g_fw_l, g_fw_h);
}

static DEVICE_ATTR(chip_start_tx_mode, S_IWUSR | S_IRUGO, chip_start_tx_mode_show, chip_start_tx_mode_store);
static DEVICE_ATTR(chip_vrect, S_IRUGO, chip_vrect_show, NULL);
static DEVICE_ATTR(chip_vout, S_IWUSR | S_IRUGO, chip_vout_show, chip_vout_store);
static DEVICE_ATTR(chip_iout, S_IRUGO, chip_iout_show, NULL);
static DEVICE_ATTR(chip_version, S_IRUGO, chip_version_show, NULL);
static DEVICE_ATTR(chip_debug, S_IWUSR | S_IRUGO, chip_debug_show, chip_debug_store);
static DEVICE_ATTR(chip_gpio, S_IWUSR | S_IRUGO, chip_gpio_show, chip_gpio_store);

static struct attribute *nu1668_sysfs_attrs[] = {
	&dev_attr_chip_start_tx_mode.attr,
	&dev_attr_chip_vrect.attr,
	&dev_attr_chip_vout.attr,
	&dev_attr_chip_iout.attr,
	&dev_attr_chip_version.attr,
	&dev_attr_chip_debug.attr,
	&dev_attr_chip_gpio.attr,
	NULL,
};

static const struct attribute_group nu1668_sysfs_group_attrs = {
	.attrs = nu1668_sysfs_attrs,
};

enum nu1668_property_id {
	NU1668_STATUS,
	NU1668_CHARGE_TYPE,
	NU1668_HEALTH,
	NU1668_PRESENT,
	NU1668_ONLINE,
	NU1668_TECHNOLOGY,
	NU1668_MANUFACTURER,
	NU1668_ENERGY_NOW,
	NU1668_CAPACITY,
	NU1668_CHARGE_EMPTY,
	NU1668_CURRENT_NOW,
	NU1668_CHARGE_FULL_DESIGN,
	NU1668_ENERGY_AVG,
	NU1668_TIME_TO_FULL_NOW,
	NU1668_SCOPE,
	NU1668_CAPACITY_ALERT_MIN,
	NU1668_PROP_MAX,
};

static enum power_supply_property nu1668_wireless_properties[NU1668_PROP_MAX] = {
    [NU1668_STATUS] = POWER_SUPPLY_PROP_STATUS,
	[NU1668_CHARGE_TYPE] = POWER_SUPPLY_PROP_CHARGE_TYPE,
	[NU1668_HEALTH] = POWER_SUPPLY_PROP_HEALTH,
	[NU1668_ONLINE] = POWER_SUPPLY_PROP_ONLINE,
	[NU1668_TECHNOLOGY] = POWER_SUPPLY_PROP_TECHNOLOGY,
	[NU1668_MANUFACTURER] = POWER_SUPPLY_PROP_MANUFACTURER,
	[NU1668_ENERGY_NOW] = POWER_SUPPLY_PROP_ENERGY_NOW,
	[NU1668_CAPACITY] = POWER_SUPPLY_PROP_CAPACITY,
	[NU1668_CHARGE_EMPTY] = POWER_SUPPLY_PROP_CHARGE_EMPTY,
	[NU1668_CURRENT_NOW] = POWER_SUPPLY_PROP_CURRENT_NOW,
	[NU1668_CHARGE_FULL_DESIGN] = POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	[NU1668_ENERGY_AVG] = POWER_SUPPLY_PROP_ENERGY_AVG,
	[NU1668_TIME_TO_FULL_NOW] = POWER_SUPPLY_PROP_TIME_TO_FULL_NOW,
	[NU1668_SCOPE] = POWER_SUPPLY_PROP_SCOPE,
	[NU1668_CAPACITY_ALERT_MIN] = POWER_SUPPLY_PROP_CAPACITY_ALERT_MIN,
};

static int nu1668_get_property_id(enum power_supply_property prop)
{
	int i;

	for (i = 0; i < NU1668_PROP_MAX; i++)
		if (nu1668_wireless_properties[i] == prop)
			return i;

	pr_err("No property id for property %d in nu1668\n", prop);

	return -ENOENT;
}

static int nu1668_wireless_set_property(struct power_supply *psy,
		enum power_supply_property prop,
		const union power_supply_propval *val)
{
	//int ret;
	//struct nu1668_chg *chip = power_supply_get_drvdata(psy);
	int prop_id;

	prop_id = nu1668_get_property_id(prop);
	if (prop_id < 0) {
		//nu1668_vout_enable(0);
		return -ENODATA;
	}

	switch (prop_id) {
		case NU1668_STATUS:
			break;
		case NU1668_CHARGE_TYPE:
			break;
		case NU1668_HEALTH:
			break;

		case NU1668_ONLINE:
			break;
		case NU1668_TECHNOLOGY:
			break;
		case NU1668_MANUFACTURER:
			break;

		case NU1668_ENERGY_NOW:
			break;
		case NU1668_CAPACITY:
			break;
		case NU1668_CHARGE_EMPTY:
			break;
		 
	         default:
		   return -EINVAL;
	}

	return 0;
}


static int nu1668_wireless_get_property(struct power_supply *psy,
				enum power_supply_property psp,
				union power_supply_propval *val)
{
	//struct nu1668_chg *chip = power_supply_get_drvdata(psy);
	//enum power_supply_ext_property ext_psp = (enum power_supply_ext_property) psp;
	struct nu1668_chg *chip = power_supply_get_drvdata(psy);
	//int result;
	//int ret;
	//u8 reg_val;
	int prop_id;

	//nu1668_vout_enable(1);
	prop_id = nu1668_get_property_id(psp);
	if (prop_id < 0) {
		//nu1668_vout_enable(0);
		return -ENODATA;
	}

	switch (prop_id) {
		case NU1668_STATUS:
			if (get_wls_det_gpio_val(chip))
			 	val->intval = 1;
			else
				val->intval = 0;
			//pr_info("%s: nu1668 status (%d)\n", __func__, val->intval);
			break;
		case NU1668_CHARGE_TYPE:
		case NU1668_HEALTH:
			return -ENODATA;
#if 0
		case NU1668_VOLTAGE_MAX:
			break;
#endif
		case NU1668_CURRENT_NOW:
		case NU1668_CHARGE_FULL_DESIGN:
			return -ENODATA;
		case NU1668_ONLINE:
			val->intval = get_wls_det_gpio_val(chip);
			//pr_info("%s: nu1668 online (%d)\n", __func__, val->intval);
			break;
		case NU1668_MANUFACTURER:
			break;
		case NU1668_ENERGY_NOW: /* vout */
			val->intval = nu1668_get_adc(chip, MFC_ADC_VOUT);
			pr_info("%s: vout (%d)\n", __func__, val->intval);
			break;
		case NU1668_ENERGY_AVG: /* vrect */
			val->intval = nu1668_get_adc(chip, MFC_ADC_VRECT);
			pr_info("%s: vrect (%d)\n", __func__, val->intval);
			break;
		case NU1668_TIME_TO_FULL_NOW:
			break;
		case NU1668_SCOPE:
			break;
		case NU1668_CAPACITY_ALERT_MIN:
			break;

		default:
			//nu1668_vout_enable(0);
			return -ENODATA;
	}

	//nu1668_vout_enable(0);
	return 0;
}


static const struct regmap_config nu1668_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0xFFFF,
};

static int nu1668_prop_is_writeable(struct power_supply *psy,
		enum power_supply_property psp)
{
	int rc;

	switch (psp) {
	/*case POWER_SUPPLY_PROP_INPUT_VOLTAGE_REGULATION:
		return 1;*/
	default:
		rc = 0;
		break;
	}

	return rc;
}

static int nu1668_probe(struct i2c_client *client,const struct i2c_device_id *id)
{
	int ret = 0;
	struct nu1668_chg *chip;
	//struct kobject *nu1668_kobj;
	struct power_supply_config nu1668_psy_cfg = {};

	chip = devm_kzalloc(&client->dev, sizeof(*chip), GFP_KERNEL);
	if (!chip) {
		dev_err(&client->dev, "i2c allocated device info data failed!\n");
		return -ENOMEM;
	}

	dev_err(chip->dev, "[nu1668] [%s] enter! \n", __func__);

	chip->regmap = regmap_init_i2c(client, &nu1668_regmap_config);
	if (!chip->regmap) {
		dev_err(&client->dev, "parent regmap is missing\n");
		return -EINVAL;
	}

	chip->client = client;
	chip->dev = &client->dev;

	chip->online = 0;

	device_init_wakeup(&client->dev, true);
	i2c_set_clientdata(client, chip);

	ret = nu1668_parse_dt(chip);
	ret = nu1668_gpio_init(chip);

	mutex_init(&chip->wireless_chg_fw_update_lock);
	mutex_init(&chip->wireless_chg_lock);
	mutex_init(&chip->wireless_chg_int_lock);
	mutex_init(&chip->wireless_chg_current_step_lock);
	spin_lock_init(&chip->sp_lock);
	INIT_DELAYED_WORK(&chip->wpc_fw_update_work, nu1668_wpc_fw_update_work);//colin
	INIT_DELAYED_WORK(&chip->wireless_work, nu1668_wireless_work);
	INIT_DELAYED_WORK(&chip->wireless_int_work, nu1668_wireless_int_work);
	INIT_DELAYED_WORK(&chip->wireless_det_work, nu1668_wireless_det_work);
	INIT_DELAYED_WORK(&chip->rx_sys_op_mode_read_work, nu1668_rx_sys_op_mode_read_work);
	INIT_DELAYED_WORK(&chip->rx_current_step_config_work, nu1668_rx_current_step_config_work);
	INIT_DELAYED_WORK(&chip->wireless_read_tx_reg_work, nu1668_wireless_read_tx_reg_work);
	INIT_DELAYED_WORK(&chip->wireless_tx_reg_monitor_work, nu1668_wireless_tx_reg_monitor_work);

	chip->nu1668_psy_d.name                    = "nu1668";
	//chip->wip_psy_d.type                    = POWER_SUPPLY_TYPE_WIRELESS;
	chip->nu1668_psy_d.get_property            = nu1668_wireless_get_property;
	chip->nu1668_psy_d.set_property            = nu1668_wireless_set_property;
	chip->nu1668_psy_d.properties            = nu1668_wireless_properties;
	chip->nu1668_psy_d.num_properties        = ARRAY_SIZE(nu1668_wireless_properties);
	chip->nu1668_psy_d.property_is_writeable = nu1668_prop_is_writeable,

	nu1668_psy_cfg.drv_data = chip;

	chip->nu1668_psy = devm_power_supply_register(chip->dev, &chip->nu1668_psy_d, &nu1668_psy_cfg);
	if (IS_ERR(chip->nu1668_psy)) {
		dev_err(chip->dev, "Couldn't register wip psy rc=%ld\n", PTR_ERR(chip->nu1668_psy));
		return ret;
	}

	if(chip->client->irq) {
		ret = devm_request_threaded_irq(&chip->client->dev, chip->client->irq, NULL,
				nu1668_chg_stat_handler,
				(IRQF_TRIGGER_FALLING |  IRQF_TRIGGER_RISING | IRQF_ONESHOT),
				"nu1668_chg_stat_irq", chip);
		if (ret) {
			dev_err(chip->dev, "Failed irq = %d ret = %d\n", chip->client->irq, ret);
		}
	} 
	//enable_irq_wake(chip->client->irq);
	//enable_irq(chip->client->irq);

	if(chip->wl_det_gpio_irq) {
		ret = devm_request_threaded_irq(&chip->client->dev, chip->wl_det_gpio_irq, NULL,
				nu1668_chg_det_handler,
				(IRQF_TRIGGER_FALLING |  IRQF_TRIGGER_RISING | IRQF_ONESHOT),
				"nu1668_chg_det_irq", chip);
		if (ret) {
			dev_err(chip->dev, "Failed to request nu1668_chg_det_irq ret = %d\n", ret);
		}
	} 
	//enable_irq_wake(chip->wl_det_gpio_irq);
	//enable_irq(chip->wl_det_gpio_irq);


/*
	chip->kobj = nu1668_kobj = kobject_create_and_add("nu1668", NULL);
	if (!nu1668_kobj) {
		dev_err(chip->dev, "kobject_create_and_add fail");
		goto error_sysfs;
	}
*/

	ret = sysfs_create_group(&chip->client->dev.kobj, &nu1668_sysfs_group_attrs);
	if (ret < 0)
	{
		dev_err(chip->dev, "sysfs_create_group fail %d\n", ret);
		goto error_sysfs;
	}

	g_chip = chip;

	schedule_delayed_work(&chip->wpc_fw_update_work, msecs_to_jiffies(40*1000));
	schedule_delayed_work(&chip->wireless_tx_reg_monitor_work, msecs_to_jiffies(80*1000));

	g_chip->is_tx_mode = false; //init tx mode value

	g_chip->is_force_upgrade_fw = false; //init orce_upgrade_fw value
	dev_err(chip->dev, "[nu1668] [%s] success! \n", __func__);

	return 0;


error_sysfs:
	sysfs_remove_group(&chip->client->dev.kobj, &nu1668_sysfs_group_attrs);
	dev_err(chip->dev, "[nu1668] [%s] nu1668 probe error_sysfs! \n", __func__);


	mutex_destroy(&chip->wireless_chg_fw_update_lock);
	mutex_destroy(&chip->wireless_chg_lock);
	mutex_destroy(&chip->wireless_chg_int_lock);
	mutex_destroy(&chip->wireless_chg_current_step_lock);

	if (chip->irq_gpio > 0)
		gpio_free(chip->irq_gpio);

	return 0;
}

static int nu1668_remove(struct i2c_client *client)
{
	struct nu1668_chg *chip = i2c_get_clientdata(client);

	sysfs_remove_group(&chip->client->dev.kobj, &nu1668_sysfs_group_attrs);
/*
	if (g_chip->kobj) {
		kobject_put(g_chip->kobj);
		g_chip->kobj = NULL;
	}
*/

	cancel_delayed_work_sync(&chip->wpc_fw_update_work);
	cancel_delayed_work_sync(&chip->wireless_work);
	cancel_delayed_work_sync(&chip->wireless_int_work);

	if (gpio_is_valid(g_chip->irq_gpio)) {
		gpio_free(g_chip->irq_gpio);
	}

	if (gpio_is_valid(g_chip->wl_txon_gpio)) {
		gpio_free(g_chip->wl_txon_gpio);
	}

	return 0;
}

static const struct i2c_device_id nu1668_id[] = {
	{nu1668_DRIVER_NAME, 0},
	{},
};
MODULE_DEVICE_TABLE(i2c, nu1668_id);

static struct of_device_id  nu1668_match_table[] = {
	{ .compatible = "nuvolta,nu1668-charger",},
	{}
};

static struct i2c_driver nu1668_driver = {
	.driver = {
		.name = nu1668_DRIVER_NAME,
		.of_match_table = nu1668_match_table,
	},
	.probe = nu1668_probe,
	.remove = nu1668_remove,
	.id_table = nu1668_id,
};

static int __init nu1668_init(void)
{
	int ret;

	ret = i2c_add_driver(&nu1668_driver);
	if (ret)
		printk(KERN_ERR "nu1668 i2c driver init failed!\n");

	return ret;
}

static void __exit nu1668_exit(void)
{
	i2c_del_driver(&nu1668_driver);
}

module_init(nu1668_init);
module_exit(nu1668_exit);

MODULE_AUTHOR("colin");
MODULE_DESCRIPTION("NUVOLTA Wireless Power Charger Monitor driver");
MODULE_LICENSE("GPL");
