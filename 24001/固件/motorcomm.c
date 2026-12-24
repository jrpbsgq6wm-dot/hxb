/*
 * drivers/net/phy/motorcomm.c
 *
 * Driver for Motorcomm PHYs
 *
 * This program is free software; you can redistribute	it and/or modify it
 * under  the terms of	the GNU General  Public License as published by the
 * Free Software Foundation;  either version 2 of the  License, or (at your
 * option) any later version.
 *
 */
#include <linux/phy.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/of.h>

#define YT8512H_EXT_REG_ADDR_OFFSET_REG	0x1E
#define YT8512H_EXT_REG_DATA_REG	0x1F
#define YT8512H_EXT_LED1_CFG	0x40C3
#define YT8512H_EXT_LED0_CFG	0x40C0

#define YT8521SH_EXT_REG_ADDR_OFFSET_REG	0x1E
#define YT8521SH_EXT_REG_DATA_REG	0x1F
#define YT8521SH_EXT_LED2_CFG	0xA00E
#define YT8521SH_EXT_LED1_CFG	0xA00D
#define YT8521SH_EXT_COMMON_RGMII_CFG1	0xA003
#define YT8521SH_EXT_REG_TX_OFFSET	0
#define YT8521SH_EXT_REG_RX_OFFSET	10

#define PHY_ID_YT8531                 0x4f51e91b

#define YT8531_EXT_REG_ADDR           0x1E
#define YT8531_EXT_REG_DATA           0x1F
#define YT8531_EXT_RGMII_CONFIG1      0xA003

#define YT8531_TX_DELAY_SHIFT         0
#define YT8531_RX_DELAY_SHIFT         10
#define YT8531_TX_DELAY_MASK          (0xF << YT8531_TX_DELAY_SHIFT)
#define YT8531_RX_DELAY_MASK          (0xF << YT8531_RX_DELAY_SHIFT)



static unsigned long phy_tx_delay = 0;
static unsigned long phy_rx_delay = 0;

MODULE_DESCRIPTION("Motorcomm PHY driver");
MODULE_LICENSE("GPL");

static int yt8531_config_init(struct phy_device *phydev)
{
	struct device_node *of_node;
	u32 tx_delay = 0;
	u32 rx_delay = 0;
	int value;
	int ret;

	of_node = phydev->mdio.dev.of_node;

	if (of_node) {
		of_property_read_u32(of_node, "phy-tx-delay", &tx_delay);
		of_property_read_u32(of_node, "phy-rx-delay", &rx_delay);
	}

	if (tx_delay > 0xF)
		tx_delay = 0xF;

	if (rx_delay > 0xF)
		rx_delay = 0xF;

	/* 读取 YT8531 扩展 RGMII 配置寄存器 */
	ret = phy_write(phydev, YT8531_EXT_REG_ADDR,
			YT8531_EXT_RGMII_CONFIG1);
	if (ret < 0)
		return ret;

	value = phy_read(phydev, YT8531_EXT_REG_DATA);
	if (value < 0)
		return value;

	/* 清除原来的 TX/RX 延时配置 */
	value &= ~(YT8531_TX_DELAY_MASK | YT8531_RX_DELAY_MASK);

	/* 写入新的 TX/RX 延时 */
	value |= (tx_delay << YT8531_TX_DELAY_SHIFT);
	value |= (rx_delay << YT8531_RX_DELAY_SHIFT);

	ret = phy_write(phydev, YT8531_EXT_REG_ADDR,
			YT8531_EXT_RGMII_CONFIG1);
	if (ret < 0)
		return ret;

	ret = phy_write(phydev, YT8531_EXT_REG_DATA, value);
	if (ret < 0)
		return ret;

	return 0;
}

static int yt8512h_config_init(struct phy_device *phydev)
{
	int value;

	/* Reset phy */
	phy_write(phydev, MII_BMCR, BMCR_RESET);
	while (BMCR_RESET & phy_read(phydev, MII_BMCR))
		msleep(30);

	value = phy_read(phydev, MII_BMCR);
	phy_write(phydev, MII_BMCR, (value & ~BMCR_PDOWN));
	msleep(50);

	/* Config LED1 to ON when phy link up */
	phy_write(phydev, YT8512H_EXT_REG_ADDR_OFFSET_REG, YT8512H_EXT_LED1_CFG);
	msleep(50);
	phy_write(phydev, YT8512H_EXT_REG_DATA_REG, 0x0030);
	msleep(50);

	/* Config LED0 to BLINK when phy link up and tx rx active */
	phy_write(phydev, YT8512H_EXT_REG_ADDR_OFFSET_REG, YT8512H_EXT_LED0_CFG);
	msleep(50);
	phy_write(phydev, YT8512H_EXT_REG_DATA_REG, 0x0330);

	return 0;
}

static int yt8521sh_config_init(struct phy_device *phydev)
{
	struct device_node *of_node = phydev->mdio.dev.of_node;
	int value;

	/* Reset phy */
	phy_write(phydev, MII_BMCR, BMCR_RESET);
	while (BMCR_RESET & phy_read(phydev, MII_BMCR))
		msleep(30);

	value = phy_read(phydev, MII_BMCR);
	phy_write(phydev, MII_BMCR, (value & ~BMCR_PDOWN));
	msleep(50);

	/* Config LED2 to ON when phy link up */
	phy_write(phydev, YT8521SH_EXT_REG_ADDR_OFFSET_REG, YT8521SH_EXT_LED2_CFG);
	msleep(50);
	phy_write(phydev, YT8521SH_EXT_REG_DATA_REG, 0x0070);

	/* Config LED1 to BLINK when phy link up and tx rx active */
	phy_write(phydev, YT8521SH_EXT_REG_ADDR_OFFSET_REG, YT8521SH_EXT_LED1_CFG);
	msleep(50);
	phy_write(phydev, YT8521SH_EXT_REG_DATA_REG, 0x0670);

	/* Get phy tx/rx delay vlaues from devicetree */
	if(!of_property_read_u32(of_node, "phy-tx-delay", &value))
		phy_tx_delay = value;

	if(!of_property_read_u32(of_node, "phy-rx-delay", &value))
		phy_rx_delay = value;

	/* Read rgmii cfg1 */
	phy_write(phydev, YT8521SH_EXT_REG_ADDR_OFFSET_REG, YT8521SH_EXT_COMMON_RGMII_CFG1);
	msleep(50);
	value = phy_read(phydev, YT8521SH_EXT_REG_DATA_REG);
	msleep(50);

	value &= ~((0xF << YT8521SH_EXT_REG_TX_OFFSET) |
			(0xF << YT8521SH_EXT_REG_RX_OFFSET));

	value |= ((phy_tx_delay & 0xF) << YT8521SH_EXT_REG_TX_OFFSET);
	value |= ((phy_rx_delay & 0xF) << YT8521SH_EXT_REG_RX_OFFSET);

	/* Config phy tx/rx delay */
	phy_write(phydev, YT8521SH_EXT_REG_ADDR_OFFSET_REG, YT8521SH_EXT_COMMON_RGMII_CFG1);
	msleep(50);
	phy_write(phydev, YT8521SH_EXT_REG_DATA_REG, value);

	return 0;
}

static struct phy_driver motorcomm_driver[] = {
	{
		.phy_id		= 0x00000128,
		.name		= "YT8512H Ethernet",
		.phy_id_mask	= 0x001fffff,
		.features	= PHY_BASIC_FEATURES,
		.config_init	= &yt8512h_config_init,
		.config_aneg	= &genphy_config_aneg,
		.read_status	= &genphy_read_status,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	}, {
		.phy_id		= 0x0000011a,
		.name		= "YT8521SH Gigabit Ethernet",
		.phy_id_mask	= 0x001fffff,
		.features	= PHY_GBIT_FEATURES,
		.config_init	= &yt8521sh_config_init,
		.config_aneg	= &genphy_config_aneg,
		.read_status	= &genphy_read_status,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	},{
		.phy_id		= PHY_ID_YT8531,
		.name		= "YT8531 Gigabit Ethernet",
		.phy_id_mask	= 0xffffffff,
		.features	= PHY_GBIT_FEATURES,
		.config_init	= &yt8531_config_init,
		.config_aneg	= &genphy_config_aneg,
		.read_status	= &genphy_read_status,
		.suspend	= genphy_suspend,
		.resume		= genphy_resume,
	}
};

module_phy_driver(motorcomm_driver);

static struct mdio_device_id __maybe_unused motorcomm_tbl[] = {
	{ 0x00000128, 0x001fffff },
	{ 0x0000011a, 0x001fffff },
	{ PHY_ID_YT8531, 0xffffffff },
	{ }
};

MODULE_DEVICE_TABLE(mdio, motorcomm_tbl);
