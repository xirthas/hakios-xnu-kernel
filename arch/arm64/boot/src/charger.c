/* Part of the loader (included by loader.c, not compiled alone): the battery, read through the firmware's charger protocols. */

/*
 * Battery state shared with XNU.  Qualcomm's charger firmware remains a UEFI
 * boot-service client on core 0 while XNU runs on another core.  The loader is
 * therefore the one safe place to call it; XNU only reads this cache.
 */
#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL /* "RDWBATT!" */
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent;
	int32_t voltage_mv;
	int32_t current_ma;
	int32_t temperature_c;
	uint32_t charger_action;
	uint32_t polls;
	uint32_t failures;
	uint32_t reserved;
};

/*
 * Layout returned by QcomChargerDxeLA's GetChargingAction, word offsets confirmed by dumping the
 * raw buffer on this phone: [2] state of charge, [3] charge current (signed mA), [4] battery
 * voltage (mV), [5] temperature (C). `rest` is oversized on purpose so a firmware that writes
 * more than the fields we name cannot smash the stack.
 */
struct qcom_battery_status {
	uint32_t status0, status1;
	int32_t state_of_charge;
	int32_t charge_current_ma;
	int32_t battery_voltage_mv;
	int32_t battery_temperature_c;
	uint32_t rest[26];
};

static struct loader_battery charger_shared __attribute__((aligned(0x2000))) = {
	.magic = LOADER_BATTERY_MAGIC,
	.version = LOADER_BATTERY_VERSION,
	.size = sizeof(struct loader_battery),
	.soc_percent = -1,
	.voltage_mv = -1,
	.current_ma = 0,
	.temperature_c = -273,
	.charger_action = 0xffffffffu,
};
static efi_charger_ex *CHARGER_EX;
static efi_qcom_charger *QCOM_CHARGER;
static efi_pmic_fg *PMIC_FG;
static uint64_t fg_started;
static int charger_enabled;

/* A voltage-only fallback is deliberately conservative; the real QG SOC wins whenever available. */
static int
soc_from_voltage(uint32_t mv)
{
	if (mv <= 3300) return 0;
	if (mv < 3700) return (int)((mv - 3300) * 10 / 400);
	if (mv < 3900) return 10 + (int)((mv - 3700) * 40 / 200);
	if (mv < 4200) return 50 + (int)((mv - 3900) * 40 / 300);
	if (mv < 4400) return 90 + (int)((mv - 4200) * 10 / 200);
	return 100;
}

/* Read-only status query.  No TakeAction call and no charger-limit writes are made here. */
static void
charger_poll(void)
{
	struct qcom_battery_status status;
	uint32_t action = 0xffffffffu, flags = 0, voltage = 0;
	uint8_t present = 0, plugged = 0;
	efi_status presence_status = (efi_status)-1, charger_status = (efi_status)-1;
	efi_status voltage_status = (efi_status)-1, gauge_status = (efi_status)-1;
	int have_soc = 0, have_voltage = 0;

	if (!charger_enabled) {
		return;
	}
	memset(&status, 0, sizeof(status));
	/* Some firmware returns success without touching the gauge buffer. */
	status.state_of_charge = -1;
	status.battery_temperature_c = -273;

	charger_shared.sequence++;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	charger_shared.soc_percent = -1;
	charger_shared.voltage_mv = -1;
	charger_shared.current_ma = 0;
	charger_shared.temperature_c = -273;
	charger_shared.charger_action = action;
	if (CHARGER_EX != NULL) {
		presence_status = PLAT->uefi_charger_pmic_fg ? CHARGER_EX->get_battery_presence_no_this(&present) :
		    CHARGER_EX->get_battery_presence(CHARGER_EX, &present);
		if (!EFI_ERROR(presence_status) && present) flags |= LOADER_BATTERY_PRESENT;
		charger_status = PLAT->uefi_charger_pmic_fg ? CHARGER_EX->get_charger_presence_no_this(&plugged) :
		    CHARGER_EX->get_charger_presence(CHARGER_EX, &plugged);
		if (!EFI_ERROR(charger_status) && plugged) flags |= LOADER_BATTERY_CHARGER_PRESENT;
		voltage_status = PLAT->uefi_charger_pmic_fg ? CHARGER_EX->get_battery_voltage_no_this(&voltage) :
		    CHARGER_EX->get_battery_voltage(CHARGER_EX, &voltage);
		if (!EFI_ERROR(voltage_status) && voltage >= 2500 && voltage <= 5000) {
			have_voltage = 1;
			flags |= LOADER_BATTERY_VOLTAGE_VALID;
			charger_shared.voltage_mv = (int32_t)voltage;
		}
	}
	if (PMIC_FG) {
		/* PmicFg reads current live but can reuse the boot gauge snapshot.
		 * Prefer ChargerEx voltage and expire the cached temperature like
		 * XNU's silent-source guard, even while current keeps changing. */
		efi_fg_battery gauge = { .soc = -1, .temperature_c = -273 };
		gauge_status = PMIC_FG->get_battery_status(0, &gauge);
		if (!EFI_ERROR(gauge_status) && gauge.voltage_mv >= 2500 && gauge.voltage_mv <= 5000 &&
		    (flags & LOADER_BATTERY_PRESENT)) {
			status.state_of_charge = gauge.soc;
			status.charge_current_ma = gauge.current_ma;
			if (!have_voltage) status.battery_voltage_mv = gauge.voltage_mv;
			if (seconds_since(fg_started) < 60) status.battery_temperature_c = gauge.temperature_c;
		}
	} else if (QCOM_CHARGER) {
		gauge_status = QCOM_CHARGER->get_charging_action(QCOM_CHARGER, &action, &status, 0);
	}
	if (!EFI_ERROR(gauge_status) && (PMIC_FG || action != 0xffffffffu)) {
		charger_shared.charger_action = action;
		if (status.battery_voltage_mv >= 2500 && status.battery_voltage_mv <= 5000) {
			charger_shared.voltage_mv = status.battery_voltage_mv;
			have_voltage = 1;
			flags |= LOADER_BATTERY_VOLTAGE_VALID;
		}
		/* Reject an empty buffer and the near-empty result some gauges
		 * give just after initialization while the voltage is still high. */
		int soc = status.state_of_charge;
		if (soc >= 0 && soc <= 100 && (soc || have_voltage) &&
		    !(soc < 5 && charger_shared.voltage_mv > 3600)) {
			charger_shared.soc_percent = soc;
			have_soc = 1;
			flags |= LOADER_BATTERY_VALID;
		}
		if (status.charge_current_ma >= -20000 && status.charge_current_ma <= 20000)
			charger_shared.current_ma = status.charge_current_ma;
		charger_shared.temperature_c = status.battery_temperature_c;
	}
	if (PLAT->uefi_charger_pmic_fg && !(flags & LOADER_BATTERY_PRESENT)) have_voltage = 0;
	if (!have_soc && have_voltage) {
		charger_shared.soc_percent = soc_from_voltage((uint32_t)charger_shared.voltage_mv);
		flags |= LOADER_BATTERY_VALID | LOADER_BATTERY_SOC_ESTIMATED;
	}
	if ((flags & LOADER_BATTERY_CHARGER_PRESENT) && (flags & LOADER_BATTERY_VALID) &&
	    charger_shared.soc_percent < 100 && (!PLAT->uefi_charger_pmic_fg || charger_shared.current_ma < -20)) {
		flags |= LOADER_BATTERY_CHARGING;
	}
	charger_shared.flags = flags;
	charger_shared.polls++;
	if (!(flags & LOADER_BATTERY_VALID)) charger_shared.failures++;
	if (charger_shared.polls == 1 || !(flags & LOADER_BATTERY_VALID)) {
		print("battery: query status presence=%x charger=%x voltage=%x gauge=%x; present=%d plugged=%d action=%x\n",
		    (uint64_t)presence_status, (uint64_t)charger_status, (uint64_t)voltage_status,
		    (uint64_t)gauge_status, (uint64_t)present, (uint64_t)plugged, (uint64_t)action);
	}
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	charger_shared.sequence++;
	clean_dcache((uint64_t)(uintptr_t)&charger_shared,
	    (uint64_t)(uintptr_t)&charger_shared + sizeof(charger_shared));
}
