/* SPDX-License-Identifier: MPL-2.0 */
#ifndef RW_BATTERY_HEALTH_CORE_H
#define RW_BATTERY_HEALTH_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RW_BH_DEFAULT_DESIGN_MAH  5020u
#define RW_BH_MIN_PCT             50u
#define RW_BH_MAX_PCT             100u

typedef struct {
	int32_t  current_capacity_pct;  /* 0..100 */
	int32_t  raw_current_mah;       /* AppleRawCurrentCapacity */
	int32_t  full_mah;              /* NominalChargeCapacity or AppleRawMaxCapacity */
	int32_t  design_mah;            /* DesignCapacity (fallback 5020 mAh on miatoll) */
	int32_t  soh_pct;               /* StateOfHealth from fuel gauge (1..100, 0 if unknown) */
	uint32_t cycle_count;           /* CycleCount */
	int32_t  temp_hundredths_c;     /* IOPMPowerSource Temperature (0.01 C) */
	int32_t  batt_mv;               /* Voltage (mV) */
	int32_t  instant_ma;            /* InstantAmperage / Amperage (mA) */
	bool     external_connected;
	bool     is_charging;
	bool     fully_charged;
	int32_t  pd_online;
	int32_t  pd_real_type;
	int32_t  pd_pps_active;
	int32_t  pd_epr_active;
	int32_t  pd_live_mv;
	int32_t  pd_live_ma;
	int64_t  pd_live_mw;
	int32_t  adapter_watts;
	int32_t  adapter_mv;
	int32_t  adapter_ma;
	uint32_t pmic_writes;
	char     adapter_desc[48];
} rw_bh_metrics_t;

typedef struct {
	uint32_t max_capacity_pct;
	uint32_t effective_design_mah;
	uint32_t effective_full_mah;
	uint32_t cycle_count;
	int32_t  temp_deci_c;           /* 0.1 C rounded */
	int32_t  live_deci_w;           /* 0.1 W */
	bool     is_service_recommended;
	bool     pmic_readonly_ok;
} rw_bh_summary_t;

static inline uint32_t
rw_bh_compute_health_pct(int32_t full_mah, int32_t design_mah, uint32_t *out_full, uint32_t *out_design)
{
	uint32_t d = (design_mah >= 500 && design_mah <= 20000) ? (uint32_t)design_mah : RW_BH_DEFAULT_DESIGN_MAH;
	uint32_t f = (full_mah >= 250 && full_mah <= 25000) ? (uint32_t)full_mah : d;
	uint32_t pct = (uint32_t)((((uint64_t)f * 100ULL) + ((uint64_t)d / 2ULL)) / (uint64_t)d);
	if (pct > RW_BH_MAX_PCT) {
		pct = RW_BH_MAX_PCT;
	} else if (pct < RW_BH_MIN_PCT) {
		pct = RW_BH_MIN_PCT;
	}
	if (out_full != NULL) {
		*out_full = f;
	}
	if (out_design != NULL) {
		*out_design = d;
	}
	return pct;
}

static inline int32_t
rw_bh_temp_deci_c(int32_t hundredths_c)
{
	if (hundredths_c < -4000 || hundredths_c > 12000) {
		return 0;
	}
	if (hundredths_c >= 0) {
		return (hundredths_c + 5) / 10;
	}
	return (hundredths_c - 5) / 10;
}

static inline int32_t
rw_bh_compute_live_deci_w(const rw_bh_metrics_t *m)
{
	if (m == NULL) {
		return 0;
	}
	if (!m->external_connected && m->pd_online <= 0) {
		return 0;
	}
	if (m->pd_live_mw > 0) {
		return (int32_t)((m->pd_live_mw + 50LL) / 100LL);
	}
	if (m->adapter_mv > 0 && m->adapter_ma > 0) {
		int64_t mw = ((int64_t)m->adapter_mv * (int64_t)m->adapter_ma) / 1000LL;
		return (int32_t)((mw + 50LL) / 100LL);
	}
	if (m->batt_mv > 0 && m->instant_ma > 0) {
		int64_t mw = ((int64_t)m->batt_mv * (int64_t)m->instant_ma) / 1000LL;
		return (int32_t)((mw + 50LL) / 100LL);
	}
	if (m->adapter_watts > 0) {
		return m->adapter_watts * 10;
	}
	return 0;
}

static inline void
rw_bh_build_summary(const rw_bh_metrics_t *m, rw_bh_summary_t *out)
{
	if (out == NULL) {
		return;
	}
	memset(out, 0, sizeof(*out));
	if (m == NULL) {
		out->max_capacity_pct = 100u;
		out->effective_design_mah = RW_BH_DEFAULT_DESIGN_MAH;
		out->effective_full_mah = RW_BH_DEFAULT_DESIGN_MAH;
		out->pmic_readonly_ok = true;
		return;
	}
	out->max_capacity_pct = rw_bh_compute_health_pct(
	    m->full_mah, m->design_mah, &out->effective_full_mah, &out->effective_design_mah);
	if (m->soh_pct >= 1 && m->soh_pct <= 100) {
		uint32_t pct = (uint32_t)m->soh_pct;
		if (pct < RW_BH_MIN_PCT) pct = RW_BH_MIN_PCT;
		if (pct > RW_BH_MAX_PCT) pct = RW_BH_MAX_PCT;
		out->max_capacity_pct = pct;
	}
	out->cycle_count = (m->cycle_count <= 20000u) ? m->cycle_count : 0u;
	out->is_service_recommended = (out->max_capacity_pct < 80u);
	out->pmic_readonly_ok = (m->pmic_writes == 0u);
	out->temp_deci_c = rw_bh_temp_deci_c(m->temp_hundredths_c);
	out->live_deci_w = rw_bh_compute_live_deci_w(m);
}

#endif /* RW_BATTERY_HEALTH_CORE_H */
