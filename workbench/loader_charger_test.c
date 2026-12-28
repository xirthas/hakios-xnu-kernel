/* Exercise the actual firmware dispatch and shared page without a phone. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "efi.h"

static struct { int uefi_charger, uefi_charger_pmic_fg; } platform = { 1, 1 };
#define PLAT (&platform)
static efi_boot_services services;
#define BS (&services)
static uint64_t now;
#define READ_SYSREG(name) now
static uint64_t seconds_since(uint64_t then) { return now - then; }
static void print(const char *fmt, ...) { (void)fmt; }
static void clean_dcache(uint64_t start, uint64_t end) { assert(start < end); }
#include "src/charger.c"
#include "src/charger_start.c"

_Static_assert(offsetof(efi_pmic_fg, get_battery_status) == 0x18, "PmicFg slot");
_Static_assert(sizeof(efi_fg_battery) == 20, "PmicFg result");
_Static_assert(offsetof(efi_charger_ex, get_battery_voltage_no_this) == 0x18, "ChargerEx slot");

static efi_fg_battery reading = { 70, -180, 4070, 32, 4070 };
static uint8_t present = 1;
static int empty;
static efi_status battery(uint8_t *p) { *p = present; return 0; }
static efi_status plugged(uint8_t *p) { *p = 1; return 0; }
static efi_status voltage(uint32_t *p) { *p = 4080; return 0; }
static efi_status gauge(uint32_t index, efi_fg_battery *p)
{
	assert(index == 0);
	if (!empty) *p = reading;
	return 0;
}
static efi_charger_ex ex = {
	.revision = 0x10004, .get_charger_presence_no_this = plugged,
	.get_battery_presence_no_this = battery, .get_battery_voltage_no_this = voltage,
};
static efi_pmic_fg fg = { .revision = 0x10018, .get_battery_status = gauge };
static efi_qcom_charger legacy;
static efi_status init(efi_qcom_charger *self, uint8_t enable)
{
	assert(self == &legacy && enable);
	return 0;
}
static efi_status action(efi_qcom_charger *self, uint32_t *what, void *out, uint8_t display)
{
	assert(self == &legacy && !display);
	if (!empty) {
		*what = 3;
		*(struct qcom_battery_status *)out = (struct qcom_battery_status){
		    .state_of_charge = 45, .battery_voltage_mv = 3900, .battery_temperature_c = 28 };
	}
	return 0;
}
static efi_status locate(const efi_guid *guid, void *key, void **out)
{
	const efi_guid ex_id = QCOM_CHARGER_EX_GUID, fg_id = QCOM_PMIC_FG_GUID, old_id = QCOM_CHARGER_GUID;
	assert(!key);
	if (!memcmp(guid, &ex_id, sizeof(ex_id))) {
		if (!platform.uefi_charger_pmic_fg) return EFI_ERROR_BIT | 14;
		*out = &ex;
	} else if (platform.uefi_charger_pmic_fg) {
		assert(!memcmp(guid, &fg_id, sizeof(fg_id)));
		*out = &fg;
	} else {
		assert(!memcmp(guid, &old_id, sizeof(old_id)));
		*out = &legacy;
	}
	return 0;
}

int main(void)
{
	services.locate_protocol = locate;
	charger_start();
	assert(charger_shared.soc_percent == 70 && charger_shared.voltage_mv == 4080);
	assert(charger_shared.current_ma == -180 && charger_shared.temperature_c == 32);
	assert(charger_shared.flags == 0x1f && charger_shared.sequence == 2);
	now = 60;
	reading.current_ma = 180;
	charger_poll();
	assert(charger_shared.temperature_c == -273 && !(charger_shared.flags & LOADER_BATTERY_CHARGING));
	empty = 1;
	charger_poll();
	assert(charger_shared.flags & LOADER_BATTERY_SOC_ESTIMATED);
	assert(!charger_shared.current_ma && charger_shared.temperature_c == -273);
	present = 0;
	charger_poll();
	assert(!(charger_shared.flags & LOADER_BATTERY_VALID) && charger_shared.soc_percent == -1);

	charger_enabled = 0;
	ex.revision++;
	fg.revision++;
	charger_start();
	assert(!charger_enabled && !PMIC_FG && !CHARGER_EX);
	platform.uefi_charger_pmic_fg = 0;
	legacy.initialize = init;
	legacy.get_charging_action = action;
	charger_start();
	assert(!(charger_shared.flags & LOADER_BATTERY_VALID));
	empty = 0;
	charger_poll();
	assert(charger_shared.soc_percent == 45 && charger_shared.temperature_c == 28);
	puts("loader charger protocols ok");
	return 0;
}
