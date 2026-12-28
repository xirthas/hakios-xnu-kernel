/* Part of the loader (included by loader.c, not compiled alone): the firmware's charger protocols found, the first reading (charger.c reads). */
static void
charger_start(void)
{
	static const efi_guid charger_ex_guid = QCOM_CHARGER_EX_GUID;
	static const efi_guid qcom_charger_guid = QCOM_CHARGER_GUID;
	efi_status ex_status, qcom_status, init_status = 0;

	if (charger_enabled || !PLAT->uefi_charger) {
		return;
	}
	ex_status = BS->locate_protocol(&charger_ex_guid, NULL, (void **)&CHARGER_EX);
	if (EFI_ERROR(ex_status)) CHARGER_EX = NULL;
	if (PLAT->uefi_charger_pmic_fg) {
		static const efi_guid fg_guid = QCOM_PMIC_FG_GUID;
		/* Do not probe by calling both ABIs. Only the verified revisions
		 * accept these signatures. No charger policy or initialization call. */
		qcom_status = BS->locate_protocol(&fg_guid, NULL, (void **)&PMIC_FG);
		if (EFI_ERROR(qcom_status)) PMIC_FG = NULL;
		print("battery: ChargerEx (no This) revision=%x PmicFg revision=%x\n",
		    CHARGER_EX ? CHARGER_EX->revision : 0, PMIC_FG ? PMIC_FG->revision : 0);
		if (CHARGER_EX && (CHARGER_EX->revision != 0x10004 || !CHARGER_EX->get_battery_presence_no_this ||
		    !CHARGER_EX->get_charger_presence_no_this || !CHARGER_EX->get_battery_voltage_no_this)) CHARGER_EX = NULL;
		if (PMIC_FG && (PMIC_FG->revision != 0x10018 || !PMIC_FG->get_battery_status)) PMIC_FG = NULL;
		fg_started = READ_SYSREG(CNTVCT_EL0);
	} else {
		qcom_status = BS->locate_protocol(&qcom_charger_guid, NULL, (void **)&QCOM_CHARGER);
		if (EFI_ERROR(qcom_status)) QCOM_CHARGER = NULL;
		if (QCOM_CHARGER) init_status = QCOM_CHARGER->initialize(QCOM_CHARGER, 1);
	}
	charger_enabled = CHARGER_EX != NULL || QCOM_CHARGER != NULL || PMIC_FG != NULL;
	print("battery: ChargerEx=%x gauge=%x init=%x shared=%x\n", ex_status, qcom_status, init_status,
	    (uint64_t)(uintptr_t)&charger_shared);
	charger_poll();
	/* The loader's %d is unsigned. XNU prints signed current and temperature. */
	if ((charger_shared.flags & (LOADER_BATTERY_VALID | LOADER_BATTERY_VOLTAGE_VALID)) ==
	    (LOADER_BATTERY_VALID | LOADER_BATTERY_VOLTAGE_VALID)) {
		print("battery: flags=%x SOC=%d%% V=%d mV\n", (uint64_t)charger_shared.flags,
		    (uint64_t)charger_shared.soc_percent, (uint64_t)charger_shared.voltage_mv);
	} else if (!(charger_shared.flags & LOADER_BATTERY_VALID)) {
		print("battery: first reading failed\n");
	}
}
