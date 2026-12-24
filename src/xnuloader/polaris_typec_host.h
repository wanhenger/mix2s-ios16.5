/* Type-C current advertisement is independent of BC1.2 data-port detection.
 * Apply only to native C-to-C hosts, without an active PD PHY. No voltage,
 * FCC, FV, JEITA, APSD or USB data-controller changes are made here.
 * Runs on core 0 in the existing serialized charger service.
 */
static int charger_typec_host;
static struct {
	int owned, blocked, stable, rp, original_ma, original_mode, last_ma, reported_ma;
} typec_host;
static unsigned typec_host_diagnostics;

static void
typec_host_restore(int current, int mode)
{
	efi_status s;
	if (!typec_host.owned) return;
	if (current < 0 || mode < 0) {
		/* Retain ownership so a later valid sample can still roll back. */
		typec_host.blocked = 1;
		return;
	}
	/* A firmware reduction or mode change takes precedence over our policy. */
	if (current != typec_host.last_ma || (mode & 7) != 1) {
		typec_host.owned = 0;
		typec_host.blocked = 1;
		return;
	}
	s = QCOM_CHARGER->set_max_usb_current((uint32_t)typec_host.original_ma);
	if (!EFI_ERROR(s))
		s = PMIC_SCHG->set_usb_icl_mode(charger_pmic_info[0],
		    typec_host.original_mode == 6 ? 1u : 0u);
	print("charge-typec: restore=%d mode=%d status=%x\n",
	    (uint64_t)typec_host.original_ma, (uint64_t)typec_host.original_mode, s);
	typec_host.owned = 0;
	typec_host.blocked = EFI_ERROR(s) ? 1 : 0;
	typec_host.stable = 0;
	typec_host.reported_ma = 0;
}

static void
charger_typec_host_poll(const struct qcom_battery_status *b, int allowed)
{
	int usb, chgr, pd, rp, cc, legacy, rt, voltage, command, aicl;
	int current, mode, settled, thermal, phase, jeita, target = 0, next, safe;
	efi_status s;
	if (!charger_typec_host || !charger_manage || PMIC_SCHG == NULL ||
	    PMIC_SCHG->revision != 0x1000b || QCOM_CHARGER == NULL ||
	    QCOM_CHARGER->revision != 0x10007) return;
	usb = charge_trace_channel(charger_pmic_info[1], 0x13);
	chgr = charge_trace_channel(charger_pmic_info[1], 0x10);
	pd = charge_trace_read(charge_trace_channel(charger_pmic_info[1], 0x17), 0x46);
	/* PD owns its contract and input configuration. Do not write into it. */
	if (pd != 0) {
		if (pd > 0) {
			typec_host.owned = 0;
			typec_host.blocked = 1;
		}
		typec_host.stable = 0;
		if (typec_host_diagnostics++ < 8)
			print("charge-typec-state: pd=%x owned=%d blocked=%d\n", (uint64_t)(int64_t)pd,
			    (uint64_t)typec_host.owned, (uint64_t)typec_host.blocked);
		return;
	}
	/* Native wall-source setup owns the new attachment after a port swap. */
	if (allowed && (charger_port_type == 3 || charger_port_type == 5 || charger_port_type == 6)) {
		typec_host.owned = typec_host.stable = typec_host.blocked = typec_host.rp = 0;
		return;
	}
	rp = charge_trace_read(usb, 0x0b);
	cc = charge_trace_read(usb, 0x0e);
	legacy = charge_trace_read(usb, 0x0f);
	rt = charge_trace_read(usb, 0x10);
	voltage = charge_trace_read(usb, 0x09);
	command = charge_trace_read(usb, 0x40);
	aicl = charge_trace_read(usb, 0x80);
	mode = charge_trace_read(usb, 0x66);
	current = charge_trace_read(usb, 0x70);
	if (current >= 0) current *= 25;
	settled = charge_trace_read(charge_trace_channel(charger_pmic_info[1], 0x16), 7);
	thermal = charge_trace_read(chgr, 7);
	phase = charge_trace_read(chgr, 6);
	jeita = charge_trace_read(chgr, 0x90);
	if (typec_host_diagnostics++ < 8)
		print("charge-typec-state: rp=%x cc=%x legacy=%x rt=%x mode=%x configured=%d settled=%d phase=%x thermal=%x allow=%d blocked=%d\n",
		    (uint64_t)(int64_t)rp, (uint64_t)(int64_t)cc, (uint64_t)(int64_t)legacy,
		    (uint64_t)(int64_t)rt, (uint64_t)(int64_t)mode, (uint64_t)(int64_t)current,
		    (uint64_t)(int64_t)(settled * 25), (uint64_t)(int64_t)phase,
		    (uint64_t)(int64_t)thermal, (uint64_t)allowed, (uint64_t)typec_host.blocked);
	if (rp == 0x40) target = 1500;
	else if (rp == 0x20) target = 3000;
	/* Like the OEM driver, Type-C's VBUS_ERROR indication is diagnostic;
	 * actual input faults are gated by USBIN real-time OV/UV/collapse bits.
	 * Require sink role, debounced CC/VBUS, no accessory/VCONN fault, and
	 * no legacy cable. An ordinary USB-A SDP retains its USB current limit. */
	safe = allowed && (charger_port_type == 0 || charger_port_type == 2) &&
	    target && cc >= 0 && (cc & 0xdd) == 0x51 && legacy >= 0 && !(legacy & 0x0c) &&
	    rt >= 0 && (rt & 0x1f) == 0x10 && voltage == 1 && command >= 0 && !(command & 1) &&
	    aicl >= 0 && (aicl & 4) && mode >= 0 && current >= 500 && settled >= 0 &&
	    thermal >= 0 && !(thermal & 0x7f) && phase >= 0 && (phase & 7) >= 2 &&
	    jeita == 0x1f && b->battery_temperature_c >= 0 && b->battery_temperature_c < 45 &&
	    b->battery_voltage_mv >= 2500 && b->battery_voltage_mv <= 4500;
	if (!safe) {
		typec_host.stable = 0;
		typec_host_restore(current, mode);
		/* Only a sampled detach starts a new attachment's allowance. */
		if (rt >= 0 && !(rt & 0x10)) {
			typec_host.blocked = 0;
			typec_host.rp = 0;
		}
		return;
	}
	if (typec_host.owned && (current < typec_host.last_ma || (mode & 7) != 1)) {
		typec_host.owned = 0;
		typec_host.blocked = 1;
		print("charge-typec: firmware reduced input or changed mode; stopped\n");
		return;
	}
	if (typec_host.owned && current > target) {
		s = QCOM_CHARGER->set_max_usb_current((uint32_t)target);
		if (!EFI_ERROR(s)) typec_host.last_ma = target;
		else typec_host.blocked = 1;
		return;
	}
	if (typec_host.blocked) return;
	if (typec_host.rp != rp) { typec_host.rp = rp; typec_host.stable = 0; }
	if (typec_host.stable < 3) typec_host.stable++;
	if (typec_host.stable < 3) return;
	if (typec_host.owned && current >= target &&
	    typec_host.reported_ma != target) {
		print("charge-typec: verified rp=%d configured=%d settled=%d mode=%x\n",
		    (uint64_t)target, (uint64_t)current, (uint64_t)(settled * 25), (uint64_t)mode);
		typec_host.reported_ma = target;
	}
	if (!typec_host.owned) {
		/* Correct only the known enumerated USB2/USB3 fallback, never an
		 * unexplained native HC limit or another policy's configured value. */
		if (!((current == 500 && (mode & 7) == 2) ||
		    (current == 900 && (mode & 7) == 6))) return;
		if (settled * 25 < current - 100) return;
		typec_host.original_ma = current;
		typec_host.original_mode = mode & 7;
		typec_host.reported_ma = 0;
	}
	/* Once the baseline is established, configure the advertised ceiling.
	 * AICL retains its independent effective limit: a full battery can leave
	 * settled input below the ceiling without indicating a firmware derate.
	 * Never override AICL, rerun it, or rewrite its settled-current register. */
	if (current >= target) return;
	next = current + 250;
	if (next > target) next = target;
	s = QCOM_CHARGER->set_max_usb_current((uint32_t)next);
	if (!EFI_ERROR(s) && !typec_host.owned)
		s = PMIC_SCHG->set_usb_icl_mode(charger_pmic_info[0], 2u);
	if (!EFI_ERROR(s)) {
		typec_host.last_ma = next;
		typec_host.owned = 1;
	} else {
		/* The limit may have changed before HC-mode selection failed. */
		QCOM_CHARGER->set_max_usb_current((uint32_t)typec_host.original_ma);
		PMIC_SCHG->set_usb_icl_mode(charger_pmic_info[0],
		    typec_host.original_mode == 6 ? 1u : 0u);
		typec_host.blocked = 1;
	}
	print("charge-typec: rp=%d old=%d request=%d settled=%d status=%x\n",
	    (uint64_t)target, (uint64_t)current, (uint64_t)next, (uint64_t)(settled * 25), s);
}
