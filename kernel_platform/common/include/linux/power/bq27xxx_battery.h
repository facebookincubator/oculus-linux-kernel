/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_BQ27X00_BATTERY_H__
#define __LINUX_BQ27X00_BATTERY_H__

#include <linux/notifier.h>
#include <linux/power_supply.h>

enum bq27xxx_chip {
	BQ27000 = 1, /* bq27000, bq27200 */
	BQ27010, /* bq27010, bq27210 */
	BQ2750X, /* bq27500 deprecated alias */
	BQ2751X, /* bq27510, bq27520 deprecated alias */
	BQ2752X,
	BQ27500, /* bq27500/1 */
	BQ27510G1, /* bq27510G1 */
	BQ27510G2, /* bq27510G2 */
	BQ27510G3, /* bq27510G3 */
	BQ27520G1, /* bq27520G1 */
	BQ27520G2, /* bq27520G2 */
	BQ27520G3, /* bq27520G3 */
	BQ27520G4, /* bq27520G4 */
	BQ27521, /* bq27521 */
	BQ27530, /* bq27530, bq27531 */
	BQ27531,
	BQ27541, /* bq27541, bq27542, bq27546, bq27742 */
	BQ27542,
	BQ27546,
	BQ27742,
	BQ27545, /* bq27545 */
	BQ27411,
	BQ27421, /* bq27421, bq27441, bq27621 */
	BQ27425,
	BQ27426,
	BQ27441,
	BQ27621,
	BQ27Z561,
	BQ27Z758,
	BQ28Z610,
	BQ34Z100,
	BQ78Z100,
};

struct bq27xxx_device_info;
struct bq27xxx_access_methods {
	int (*read)(struct bq27xxx_device_info *di, u8 reg, bool single);
	int (*write)(struct bq27xxx_device_info *di, u8 reg, int value, bool single);
	int (*read_bulk)(struct bq27xxx_device_info *di, u8 reg, u8 *data, int len);
	int (*write_bulk)(struct bq27xxx_device_info *di, u8 reg, u8 *data, int len);
};

struct bq27xxx_reg_cache {
	int capacity;
	int flags;
};

#define BQ27XXX_MAC_LDB1 0x60
#define BQ27XXX_MAC_LDB3 0x62
#define BQ27XXX_MAC_LDB4 0x63
#define BQ27XXX_MAC_LDB6 0x65
#define BQ27XXX_LIFETIME_1_LOWER_LEN 6
#define BQ27XXX_LIFETIME_1_HIGHER_LEN 4
#define BQ27XXX_LIFETIME_4_LEN 6
#define BQ27XXX_NUM_TEMP_ZONE 7
#define BQ27XXX_TEMP_ZONE_LEN 8
struct bq27xxx_reg_lifetime_blocks {
	s16 lifetime1_lower[BQ27XXX_LIFETIME_1_LOWER_LEN];
	s8 lifetime1_higher[BQ27XXX_LIFETIME_1_HIGHER_LEN];
	u32 lifetime3;
	u16 lifetime4[BQ27XXX_LIFETIME_4_LEN];
	u32 temp_zones[BQ27XXX_NUM_TEMP_ZONE][BQ27XXX_TEMP_ZONE_LEN];
	bool temp_zones_valid[BQ27XXX_NUM_TEMP_ZONE];
};

struct bq27xxx_device_info {
	struct device *dev;
	enum bq27xxx_chip chip;
	u32 opts;
	const char *name;
	struct bq27xxx_dm_reg *dm_regs;
	u32 unseal_key;
	struct bq27xxx_access_methods bus;
	struct bq27xxx_reg_cache cache;
	int charge_design_full;
	bool removed;
	unsigned long last_update;
	union power_supply_propval last_status;
	struct delayed_work work;
	struct power_supply *bat;
	struct list_head list;
	struct mutex lock;
	u8 *regs;
	struct bq27xxx_reg_lifetime_blocks lifetime_blocks;
	u8 reg_addr;
	u16 reg_data;
	char *mac_buf;
	struct work_struct comm_fault_work;
	unsigned int comm_fail_count;
	/* comm_fail_count snapshot at the last transition. */
	unsigned int comm_fault_last_count;
	bool comm_faulted;
	int comm_fault_err;
	/* sysfs fault injection. */
	bool comm_fault_inject;
};

/* Events passed to a bq27xxx comms-fault notifier callback. */
#define BQ27XXX_COMM_FAULT_CLEARED	0
#define BQ27XXX_COMM_FAULT_DETECTED	1

struct bq27xxx_comm_fault_info {
	const char *name;
	struct power_supply *psy;
	int err;
	/* Threshold on DETECTED, full outage length on CLEARED. */
	unsigned int consecutive_failures;
};

/*
 * Detection only; the charger subscribes and owns the CTIA CRD 6.13 charge-stop
 * policy. Callbacks run on a workqueue and may sleep, but must not read back the
 * reporting gauge's power_supply (re-enters this driver's per-device lock), and
 * must be idempotent (fast flips are coalesced).
 */
int bq27xxx_register_comm_fault_notifier(struct notifier_block *nb);
int bq27xxx_unregister_comm_fault_notifier(struct notifier_block *nb);

void bq27xxx_battery_update(struct bq27xxx_device_info *di);
int bq27xxx_battery_setup(struct bq27xxx_device_info *di);
void bq27xxx_battery_teardown(struct bq27xxx_device_info *di);
extern const struct dev_pm_ops bq27xxx_battery_battery_pm_ops;

#endif
