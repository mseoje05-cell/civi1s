/* SPDX-License-Identifier: BSD-2-Clause */
/* Dual-subscription shared QMI_NAS (0x03) multiplexer for SM7325 MPSS.
 * Keeps at most two real MPSS QMI_NAS clients (one per physical subscription)
 * so iOS CommCenter's 20+ concurrent NAS clients never exhaust MPSS QMI_NAS
 * client slots or stall GLINK RX intents.
 * All state and entry points run under bb_lock. */

constexpr uint32_t ZIJIN_NAS_SVC = CBD_SVC_NAS;
constexpr uint16_t ZIJIN_NAS_REG_IND = 0x0003u;
constexpr uint16_t ZIJIN_NAS_NET_SCAN = 0x0021u;
constexpr uint16_t ZIJIN_NAS_NET_REG = 0x0022u;
constexpr uint16_t ZIJIN_NAS_SERVING_SYS_IND = 0x0024u;
constexpr uint16_t ZIJIN_NAS_SET_SYS_SEL_PREF = 0x0033u;
constexpr uint16_t ZIJIN_NAS_GET_SYS_SEL_PREF = 0x0034u;
constexpr uint16_t ZIJIN_NAS_SYS_SEL_PREF_IND = 0x0034u;
constexpr uint16_t ZIJIN_NAS_OPNAME_IND = 0x0040u;
constexpr uint16_t ZIJIN_NAS_GET_PLMN_NAME = 0x0044u;
constexpr uint16_t ZIJIN_NAS_BIND_SUB = 0x0045u;
constexpr uint16_t ZIJIN_NAS_GET_SYS_INFO = 0x004du;
constexpr uint16_t ZIJIN_NAS_SYS_INFO_IND = 0x004eu;
constexpr uint16_t ZIJIN_NAS_GET_SIG_INFO = 0x004fu;
constexpr uint16_t ZIJIN_NAS_SIG_INFO_IND = 0x0051u;
constexpr uint16_t ZIJIN_NAS_CURRENT_PLMN_IND = 0x0061u;
constexpr uint16_t ZIJIN_NAS_RF_BAND_INFO_IND = 0x0066u;
constexpr uint16_t ZIJIN_NAS_NET_REJECT_IND = 0x0068u;
constexpr uint16_t ZIJIN_NAS_CONFIG_SIG_INFO2 = 0x006cu;
constexpr uint16_t ZIJIN_NAS_DISABLE_ICCID_REQ = 0x00ebu;
constexpr uint16_t ZIJIN_NAS_DISABLE_ICCID_IND = 0x00ecu;

constexpr uint32_t ZIJIN_NAS_ERR_INFO_UNAVAIL = 0x4au;
constexpr uint16_t ZIJIN_NAS_RELAY_TXN_BASE = 0x8000u;
constexpr uint32_t ZIJIN_NAS_RELAYS = 128u;
constexpr uint32_t ZIJIN_NAS_WAITQ = 48u;
constexpr uint32_t ZIJIN_NAS_MAX_REQ = 2048u;
constexpr uint32_t ZIJIN_NAS_BIND_TIMEOUT_MS = 3000u;
constexpr uint32_t ZIJIN_NAS_BIND_RETRY_MS = 500u;
constexpr uint32_t ZIJIN_NAS_BIND_BACKOFF_MS = 30000u;
constexpr uint8_t ZIJIN_NAS_BIND_MAX_ATTEMPTS = 10u;
constexpr uint32_t ZIJIN_NAS_RELAY_TIMEOUT_MS = 6000u;
constexpr uint32_t ZIJIN_NAS_SCAN_TIMEOUT_MS = 45000u;

constexpr uint32_t ZIJIN_NAS_BIT_SYSPREF = 1u << (0x10u - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_SERVING = 1u << (0x13u - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_SYSINFO = 1u << (0x18u - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_SIGINFO = 1u << (0x19u - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_OPNAME = 1u << (0x1eu - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_20 = 1u << (0x20u - 0x10u);
constexpr uint32_t ZIJIN_NAS_BIT_REJECT = 1u << (0x21u - 0x10u);

constexpr uint32_t ZIJIN_NAS_INIT_MASK_FULL =
  ZIJIN_NAS_BIT_SYSPREF | ZIJIN_NAS_BIT_SERVING | ZIJIN_NAS_BIT_SYSINFO |
  ZIJIN_NAS_BIT_SIGINFO | ZIJIN_NAS_BIT_OPNAME | ZIJIN_NAS_BIT_20 |
  ZIJIN_NAS_BIT_REJECT;
constexpr uint32_t ZIJIN_NAS_INIT_MASK_MIN =
  ZIJIN_NAS_BIT_SYSPREF | ZIJIN_NAS_BIT_SERVING | ZIJIN_NAS_BIT_SYSINFO |
  ZIJIN_NAS_BIT_SIGINFO;

static inline bool zijin_nas_std_reg_tlv(uint32_t t, uint32_t len, uint8_t v)
{
  return t >= 0x10u && t <= 0x20u && t != 0x11u && t != 0x16u && len == 1u && v <= 1u;
}

enum ZijinNasOwnerState : uint8_t {
  ZNAS_IDLE = 0,
  ZNAS_BINDING = 1,
  ZNAS_READY = 2,
  ZNAS_BACKOFF = 3,
};

struct ZijinNasOwner {
  uint32_t local_port;          // 0 when unallocated, otherwise CBQ_PORT_BASE + slot
  uint32_t node, port;
  ZijinNasOwnerState state;
  uint8_t bind_attempts, init_reg_fallback, bind_timeout_logged;
  uint16_t int_serial, bind_txn, init_reg_txn, plmn_txn;
  uint16_t init_pref_txn, init_sysinfo_txn, init_mode_txn, unlock_target_mode;
  uint8_t mode_unlock_stage, mode_unlock_count, host_set_mode_pref;
  uint8_t host_sa_dis_valid, host_5g_mode;
  uint32_t host_sa_dis;
  uint32_t bind_sent_ms;
  uint32_t bind_retry_after;
  uint32_t bind_backoff_until;
  uint32_t reg_mask;
  uint16_t plmn_mcc, plmn_mnc;
  uint8_t plmn_pcs, plmn_queried;
  uint32_t relayed, ok, timed_out, inds;
  uint8_t pref_valid, pref_net_sel, pref_emerg;
  uint16_t pref_mode, pref_roam;
  uint32_t pref_dom, pref_usage, pref_nr_dis;
  uint64_t pref_band, pref_lte_band, pref_ext_lte_lo, pref_nr_lo;
  uint8_t sys_valid, lte_srv, lte_true, lte_dom, lte_cap, lte_roam, lte_forb, lte_rej_v, lte_rej_dom, lte_rej_cause;
  uint8_t nr_srv, gsm_srv, wcdma_srv, sys_pcs;
  uint16_t sys_mcc, sys_mnc;
  uint32_t sim_rej;
  uint32_t rej_count, last_rej_ms;
  uint8_t last_rej_rat, last_rej_dom, last_rej_cause;
  uint8_t last_sysinfo[2048];
  uint32_t last_sysinfo_len;
  uint8_t last_serving[512];
  uint32_t last_serving_len;
  uint8_t last_siginfo[256];
  uint32_t last_siginfo_len;
  uint8_t last_opname[512];
  uint32_t last_opname_len;
};

struct ZijinNasHost {
  uint8_t sub;
  uint8_t explicit_bind;
  uint8_t serving_disabled;
  uint8_t want_signal;
  uint8_t want_syspref;
  uint32_t reg_mask;
};

struct ZijinNasRelay {
  uint8_t used, sub, host_channel, host_cid;
  uint16_t host_slot, host_txn, modem_txn, msg_id;
  uint32_t sent_ms;
};

struct ZijinNasWait {
  uint8_t used, sub, host_channel, host_cid;
  uint16_t host_slot, len;
  uint32_t queued_ms;
  uint8_t sdu[512];
};

static ZijinNasOwner zijin_nas_owners[2];
static ZijinNasHost zijin_nas_hosts[CBQ_MAX_CLIENTS];
static ZijinNasRelay zijin_nas_relays[ZIJIN_NAS_RELAYS];
static ZijinNasWait zijin_nas_waitq[ZIJIN_NAS_WAITQ];
static uint8_t zijin_nas_req_buf[ZIJIN_NAS_MAX_REQ];
static uint8_t zijin_nas_sysinfo_rsp_buf[2048];
static uint16_t zijin_nas_relay_seq = ZIJIN_NAS_RELAY_TXN_BASE;
static uint8_t zijin_nas_host_seen;
static uint32_t zijin_act_first_sim_ms;
static uint8_t zijin_act_reemit_stage;
static uint8_t zijin_act_plmn_reemit[2];
static uint32_t zijin_nas_req33_logs;
static uint32_t zijin_nas_rsp33_logs;
static uint32_t zijin_nas_rej_logs;
static uint32_t zijin_nas_ims_rsp_logs;
static uint32_t zijin_nas_reg03_logs;

static inline uint64_t zijin_nas_rd64(const uint8_t *p)
{
  return static_cast<uint64_t>(cbd_rd32(p)) | (static_cast<uint64_t>(cbd_rd32(p + 4)) << 32);
}

static bool zijin_nas_is_apple_filtered(const uint8_t *sdu, uint32_t len, uint32_t *reply_err)
{
  if (!cbd_sdu_ok(sdu, len) || sdu[0] != CBQ_QMI_REQUEST) return false;
  const uint16_t msg = cbd_rd16(sdu + 3);
  const bool apple_ext = msg == 0x0099u || msg == 0x5556u || msg == 0x5557u ||
    msg == 0x5562u || msg == 0x5569u ||
    (len == 7u && !cbd_rd16(sdu + 5) && (msg == 0x0073u || msg == 0x0110u));
  if (!apple_ext) return false;
  *reply_err = (msg == 0x5569u) ? 0u : CBQ_ERR_NOT_SUPPORTED;
  return true;
}

static bool zijin_nas_sanitize_req33(const uint8_t *sdu, uint32_t len, uint8_t *out, uint32_t cap,
                                     uint32_t *out_len, bool *stripped_any,
                                     bool *has_a5_out, uint8_t *a5_val_out,
                                     bool *has_2e_out, uint32_t *val_2e_out)
{
  if (!cbd_sdu_ok(sdu, len) || !out || cap < 7u || !out_len || !stripped_any ||
      !has_a5_out || !a5_val_out || !has_2e_out || !val_2e_out)
    return false;
  *stripped_any = false;
  *has_a5_out = false;
  *a5_val_out = 0u;
  *has_2e_out = false;
  *val_2e_out = 0u;
  uint32_t pos = 7u;
  bool has_mode = false, has_nr_dis = false, has_dur = false;
  const uint32_t end = 7u + cbd_rd16(sdu + 5);
  for (uint32_t at = 7u; at + 3u <= end;) {
    const uint8_t t = sdu[at];
    const uint32_t z = cbd_rd16(sdu + at + 1);
    at += 3u;
    if (z > end - at) return false;
    if (t == 0xa5u && z >= 1u) {
      *has_a5_out = true;
      *a5_val_out = sdu[at];
    } else if (t == 0x2eu && z == 4u) {
      *has_2e_out = true;
      *val_2e_out = cbd_rd32(sdu + at);
    }
    if (t >= 0xa0u) {
      *stripped_any = true;
      at += z;
      continue;
    }
    if (pos + 3u + z > cap) return false;
    out[pos++] = t;
    out[pos++] = static_cast<uint8_t>(z & 0xffu);
    out[pos++] = static_cast<uint8_t>(z >> 8);
    if (z) memcpy(out + pos, sdu + at, z);
    pos += z;
    if (t == 0x11u) has_mode = true;
    else if (t == 0x2eu) has_nr_dis = true;
    else if (t == 0x17u) has_dur = true;
    at += z;
  }
  if ((has_mode || has_nr_dis) && !has_dur) {
    if (pos + 4u > cap) return false;
    out[pos++] = 0x17u;
    out[pos++] = 1u;
    out[pos++] = 0u;
    out[pos++] = 0u; // QMI_NAS_CHANGE_DURATION_POWER_CYCLE
  }
  memcpy(out, sdu, 5u);
  cbq_wr16(out + 5u, pos - 7u);
  *out_len = pos;
  return true;
}

static void zijin_nas_format_tlvs(const uint8_t *sdu, uint32_t len, char *buf, uint32_t cap)
{
  if (!buf || !cap) return;
  buf[0] = '\0';
  if (!cbd_sdu_ok(sdu, len)) return;
  const uint32_t end = 7u + cbd_rd16(sdu + 5);
  uint32_t pos = 0u;
  for (uint32_t at = 7u; at + 3u <= end && pos + 8u < cap;) {
    const uint32_t t = sdu[at];
    const uint32_t z = cbd_rd16(sdu + at + 1);
    at += 3u;
    if (z > end - at) break;
    const uint8_t *v = sdu + at;
    int wrote = 0;
    if (z <= 8u) {
      uint64_t val = 0u;
      for (uint32_t k = 0u; k < z; ++k)
        val |= static_cast<uint64_t>(v[k]) << (8u * k);
      wrote = snprintf(buf + pos, cap - pos, "%s%02x:%u=%llx",
                       pos ? "," : "", t, z, static_cast<unsigned long long>(val));
    } else {
      wrote = snprintf(buf + pos, cap - pos, "%s%02x:%u",
                       pos ? "," : "", t, z);
    }
    if (wrote <= 0) break;
    if (static_cast<uint32_t>(wrote) >= cap - pos) {
      pos = cap - 1u;
      break;
    }
    pos += static_cast<uint32_t>(wrote);
    at += z;
  }
}

static void zijin_nas_log_req33(uint8_t sub, uint8_t cid, const uint8_t *sdu, uint32_t len, bool filtered)
{
  if (zijin_nas_req33_logs >= 96u) return;
  zijin_nas_req33_logs++;
  char buf[160];
  zijin_nas_format_tlvs(sdu, len, buf, sizeof buf);
  printf("ZIJIN NAS req33: sub=%u cid=%u len=%u filt=%u tlvs=%s\n",
         sub, cid, len, filtered ? 1u : 0u, buf);
}

static void zijin_nas_observe_syspref(uint8_t sub, const uint8_t *sdu, uint32_t len)
{
  if (sub >= 2u || !cbd_sdu_ok(sdu, len)) return;
  if (sdu[0] != CBQ_QMI_INDICATION && (sdu[0] != CBQ_QMI_RESPONSE || cbd_error(sdu, len)))
    return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  uint8_t emerg = o.pref_emerg, net_sel = o.pref_net_sel;
  uint16_t mode = o.pref_mode, roam = o.pref_roam;
  uint32_t dom = o.pref_dom, usage = o.pref_usage, nr_dis = o.pref_nr_dis;
  uint64_t band = o.pref_band, lte_band = o.pref_lte_band, ext_lte_lo = o.pref_ext_lte_lo, nr_lo = o.pref_nr_lo;
  bool seen = false;
  const uint32_t end = 7u + cbd_rd16(sdu + 5);
  for (uint32_t at = 7u; at + 3u <= end;) {
    const uint32_t t = sdu[at];
    const uint32_t z = cbd_rd16(sdu + at + 1);
    at += 3u;
    if (z > end - at) break;
    const uint8_t *v = sdu + at;
    switch (t) {
    case 0x10u: if (z >= 1u) { emerg = v[0]; seen = true; } break;
    case 0x11u: if (z >= 2u) { mode = cbd_rd16(v); seen = true; } break;
    case 0x12u: if (z >= 8u) { band = zijin_nas_rd64(v); seen = true; } break;
    case 0x14u: if (z >= 2u) { roam = cbd_rd16(v); seen = true; } else if (z >= 1u) { roam = v[0]; seen = true; } break;
    case 0x15u: if (z >= 8u) { lte_band = zijin_nas_rd64(v); seen = true; } break;
    case 0x16u: if (z >= 1u) { net_sel = v[0]; seen = true; } break;
    case 0x18u: if (z >= 4u) { dom = cbd_rd32(v); seen = true; } break;
    case 0x21u: if (z >= 4u) { usage = cbd_rd32(v); seen = true; } break;
    case 0x24u: if (z >= 8u) { ext_lte_lo = zijin_nas_rd64(v); seen = true; } break;
    case 0x2au:
    case 0x2fu: if (z >= 8u) { nr_lo = zijin_nas_rd64(v); seen = true; } break;
    case 0x2eu: if (z >= 4u) { nr_dis = cbd_rd32(v); seen = true; } break;
    default: break;
    }
    at += z;
  }
  if (!seen) return;
  const bool changed = !o.pref_valid || o.pref_emerg != emerg || o.pref_net_sel != net_sel ||
    o.pref_mode != mode || o.pref_roam != roam || o.pref_dom != dom || o.pref_usage != usage ||
    o.pref_band != band || o.pref_lte_band != lte_band || o.pref_ext_lte_lo != ext_lte_lo ||
    o.pref_nr_lo != nr_lo || o.pref_nr_dis != nr_dis;
  if (!changed) return;
  o.pref_valid = 1u;
  o.pref_emerg = emerg;
  o.pref_net_sel = net_sel;
  o.pref_mode = mode;
  o.pref_roam = roam;
  o.pref_dom = dom;
  o.pref_usage = usage;
  o.pref_band = band;
  o.pref_lte_band = lte_band;
  o.pref_ext_lte_lo = ext_lte_lo;
  o.pref_nr_lo = nr_lo;
  o.pref_nr_dis = nr_dis;
  printf("ZIJIN NAS pref: sub=%u mode=0x%x dom=0x%x roam=0x%x net=%u usage=0x%x lte=0x%llx ext_lte=0x%llx band=0x%llx nr_band=0x%llx nr_dis=0x%x\n",
         sub, unsigned(mode), dom, unsigned(roam), unsigned(net_sel), usage,
         static_cast<unsigned long long>(lte_band),
         static_cast<unsigned long long>(ext_lte_lo),
         static_cast<unsigned long long>(band),
         static_cast<unsigned long long>(nr_lo),
         nr_dis);
}

static void zijin_nas_observe_sysinfo_diag(uint8_t sub, const uint8_t *sdu, uint32_t len)
{
  if (sub >= 2u || !cbd_sdu_ok(sdu, len)) return;
  const uint16_t msg = cbd_rd16(sdu + 3);
  if (!((sdu[0] == CBQ_QMI_INDICATION && msg == ZIJIN_NAS_SYS_INFO_IND) ||
        (sdu[0] == CBQ_QMI_RESPONSE && msg == ZIJIN_NAS_GET_SYS_INFO && !cbd_error(sdu, len))))
    return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  const uint32_t nr_srv_tlv = (msg == ZIJIN_NAS_GET_SYS_INFO) ? 0x4au : 0x4cu;
  uint8_t gsm_srv = o.gsm_srv, wcdma_srv = o.wcdma_srv, lte_srv = o.lte_srv, lte_true = o.lte_true, nr_srv = o.nr_srv;
  uint8_t lte_dom = o.lte_dom, lte_cap = o.lte_cap, lte_roam = o.lte_roam, lte_forb = o.lte_forb;
  uint8_t lte_rej_v = o.lte_rej_v, lte_rej_dom = o.lte_rej_dom, lte_rej_cause = o.lte_rej_cause;
  uint16_t mcc = o.sys_mcc, mnc = o.sys_mnc;
  uint8_t pcs = o.sys_pcs;
  uint32_t sim_rej = o.sim_rej;
  bool seen = false;
  const uint32_t end = 7u + cbd_rd16(sdu + 5);
  for (uint32_t at = 7u; at + 3u <= end;) {
    const uint32_t t = sdu[at];
    const uint32_t z = cbd_rd16(sdu + at + 1);
    at += 3u;
    if (z > end - at) break;
    const uint8_t *v = sdu + at;
    if (t == 0x12u && z >= 1u) {
      gsm_srv = v[0];
      seen = true;
    } else if (t == 0x13u && z >= 1u) {
      wcdma_srv = v[0];
      seen = true;
    } else if (t == 0x14u && z >= 2u) {
      lte_srv = v[0];
      lte_true = v[1];
      seen = true;
    } else if (t == nr_srv_tlv && z >= 1u) {
      nr_srv = v[0];
      seen = true;
    } else if (t == 0x27u && z >= 4u) {
      sim_rej = cbd_rd32(v);
      seen = true;
    } else if (t == 0x19u && z >= 26u) {
      lte_dom = v[0] ? v[1] : 0xffu;
      lte_cap = v[2] ? v[3] : 0xffu;
      lte_roam = v[4] ? v[5] : 0xffu;
      lte_forb = v[6] ? v[7] : 0xffu;
      lte_rej_v = v[16];
      lte_rej_dom = v[16] ? v[17] : 0u;
      lte_rej_cause = v[16] ? v[18] : 0u;
      if (v[19]) {
        uint16_t pmcc = 0u, pmnc = 0u;
        uint8_t ppcs = 0u;
        if (qcom_plmn_parse_net_id(v + 20, &pmcc, &pmnc, &ppcs)) {
          mcc = pmcc;
          mnc = pmnc;
          pcs = ppcs;
        }
      } else {
        mcc = 0u;
        mnc = 0u;
        pcs = 0u;
      }
      seen = true;
    }
    at += z;
  }
  if (!seen) return;
  const bool changed = !o.sys_valid || o.lte_srv != lte_srv || o.lte_true != lte_true ||
    o.lte_dom != lte_dom || o.lte_cap != lte_cap || o.lte_roam != lte_roam ||
    o.lte_forb != lte_forb || o.lte_rej_v != lte_rej_v || o.lte_rej_dom != lte_rej_dom ||
    o.lte_rej_cause != lte_rej_cause || o.nr_srv != nr_srv || o.gsm_srv != gsm_srv ||
    o.wcdma_srv != wcdma_srv || o.sim_rej != sim_rej || o.sys_mcc != mcc ||
    o.sys_mnc != mnc || o.sys_pcs != pcs;
  if (!changed) return;
  o.sys_valid = 1u;
  o.gsm_srv = gsm_srv;
  o.wcdma_srv = wcdma_srv;
  o.lte_srv = lte_srv;
  o.lte_true = lte_true;
  o.nr_srv = nr_srv;
  o.lte_dom = lte_dom;
  o.lte_cap = lte_cap;
  o.lte_roam = lte_roam;
  o.lte_forb = lte_forb;
  o.lte_rej_v = lte_rej_v;
  o.lte_rej_dom = lte_rej_dom;
  o.lte_rej_cause = lte_rej_cause;
  o.sim_rej = sim_rej;
  o.sys_mcc = mcc;
  o.sys_mnc = mnc;
  o.sys_pcs = pcs;
  printf("ZIJIN NAS sys: sub=%u lte=%u/%u dom=%u cap=%u roam=%u forb=%u rej=%u/%u/%u nr=%u g=%u w=%u sim_rej=%u plmn=%u-%0*u\n",
         sub, unsigned(lte_srv), unsigned(lte_true), unsigned(lte_dom), unsigned(lte_cap),
         unsigned(lte_roam), unsigned(lte_forb), unsigned(lte_rej_v), unsigned(lte_rej_dom),
         unsigned(lte_rej_cause), unsigned(nr_srv), unsigned(gsm_srv), unsigned(wcdma_srv),
         sim_rej, unsigned(mcc), pcs ? 3 : 2, unsigned(mnc));
}

static void zijin_nas_observe_reject(uint8_t sub, const uint8_t *sdu, uint32_t len)
{
  if (sub >= 2u || !cbd_sdu_ok(sdu, len)) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  o.rej_count++;
  o.last_rej_ms = bb_now_ms();
  uint32_t vlen = 0u;
  const uint8_t *v = cbd_find(sdu, len, 0x01u, &vlen);
  if (v && vlen >= 1u) o.last_rej_rat = v[0];
  v = cbd_find(sdu, len, 0x02u, &vlen);
  if (v && vlen >= 1u) o.last_rej_dom = v[0];
  v = cbd_find(sdu, len, 0x03u, &vlen);
  if (v && vlen >= 1u) o.last_rej_cause = v[0];
  if (zijin_nas_rej_logs >= 128u) return;
  zijin_nas_rej_logs++;
  char buf[160];
  zijin_nas_format_tlvs(sdu, len, buf, sizeof buf);
  printf("ZIJIN NAS reject: sub=%u #%u tlvs=%s\n", sub, o.rej_count, buf);
}

static bool zijin_nas_tx(uint32_t local_port, uint32_t node, uint32_t port, const uint8_t *sdu, uint32_t len)
{
  const uint32_t before = bb_tx_dropped;
  bb_queue_tx(local_port, node, port, sdu, len);
  return bb_tx_dropped == before;
}

static void zijin_nas_reply(uint8_t host_channel, uint8_t host_cid, const uint8_t *req_sdu, uint32_t err)
{
  const uint32_t n = cbq_private_answer(req_sdu, ZIJIN_NAS_SVC, host_cid, err, nullptr, 0, bb_out, sizeof bb_out);
  if (n) bb_push(host_channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
}

static uint16_t zijin_nas_next_int_txn(ZijinNasOwner &o)
{
  o.int_serial++;
  if (!o.int_serial || o.int_serial >= ZIJIN_NAS_RELAY_TXN_BASE) o.int_serial = 1u;
  return o.int_serial;
}

static uint16_t zijin_nas_next_relay_txn(void)
{
  for (uint32_t tries = 0; tries < 0x7fffu; ++tries) {
    uint16_t t = zijin_nas_relay_seq++;
    if (zijin_nas_relay_seq < ZIJIN_NAS_RELAY_TXN_BASE || zijin_nas_relay_seq == 0xffffu)
      zijin_nas_relay_seq = ZIJIN_NAS_RELAY_TXN_BASE;
    bool busy = false;
    for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
      if (zijin_nas_relays[i].used && zijin_nas_relays[i].modem_txn == t) {
        busy = true;
        break;
      }
    }
    if (!busy) return t;
  }
  return 0;
}

static uint8_t bb_nas_mux_client_sub(uint32_t slot)
{
  if (slot >= CBQ_MAX_CLIENTS) return 0u;
  return zijin_nas_hosts[slot].sub < 2u ? zijin_nas_hosts[slot].sub : 0u;
}

static void zijin_nas_clear_host_slot(uint32_t slot)
{
  if (slot < CBQ_MAX_CLIENTS) {
    bzero(&zijin_nas_hosts[slot], sizeof zijin_nas_hosts[slot]);
    bb_ims_pref_sub_on[slot] = 0;
  }
  for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
    if (zijin_nas_relays[i].used && zijin_nas_relays[i].host_slot == slot)
      zijin_nas_relays[i].used = 0;
  }
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
    if (zijin_nas_waitq[i].used && zijin_nas_waitq[i].host_slot == slot)
      zijin_nas_waitq[i].used = 0;
  }
}

static void zijin_nas_owner_release(uint8_t sub)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (o.local_port >= CBQ_PORT_BASE && o.local_port < CBQ_PORT_BASE + CBQ_MAX_CLIENTS)
    cbq_client_free(&bb_qmux, o.local_port - CBQ_PORT_BASE);
  bzero(&o, sizeof o);
}

static void zijin_nas_send_bind(uint8_t sub)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.local_port) return;
  const uint16_t txn = zijin_nas_next_int_txn(o);
  const uint8_t req[11] = {
    0u,
    static_cast<uint8_t>(txn & 0xffu), static_cast<uint8_t>(txn >> 8),
    static_cast<uint8_t>(ZIJIN_NAS_BIND_SUB & 0xffu), static_cast<uint8_t>(ZIJIN_NAS_BIND_SUB >> 8),
    4u, 0u,
    0x01u, 1u, 0u, sub
  };
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, sizeof req)) {
    o.state = ZNAS_BINDING;
    o.bind_txn = txn;
    o.bind_sent_ms = bb_now_ms();
    o.bind_retry_after = 0u;
    o.bind_backoff_until = 0u;
    o.bind_attempts++;
  }
}

static void zijin_nas_enter_backoff(uint8_t sub, const char *reason, uint32_t err)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  o.state = ZNAS_BACKOFF;
  o.bind_retry_after = 0u;
  o.bind_backoff_until = bb_now_ms() + ZIJIN_NAS_BIND_BACKOFF_MS;
  printf("ZIJIN NAS mux: owner sub=%u bind backoff (%s err=0x%x after %u attempts, retry in %u ms)\n",
         sub, reason ? reason : "fail", err, o.bind_attempts, ZIJIN_NAS_BIND_BACKOFF_MS);
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
    ZijinNasWait &w = zijin_nas_waitq[i];
    if (!w.used || w.sub != sub) continue;
    if (w.host_slot < CBQ_MAX_CLIENTS) {
      const struct cbq_client &cl = bb_qmux.client[w.host_slot];
      if (cl.used && cl.service == ZIJIN_NAS_SVC && cl.channel == w.host_channel && cl.cid == w.host_cid)
        zijin_nas_reply(w.host_channel, w.host_cid, w.sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
    }
    w.used = 0u;
  }
}

static void bb_nas_mux_send_reg_mask(uint8_t sub, uint32_t mask, bool is_init)
{
  if (sub >= 2u || !mask) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.local_port) return;
  uint8_t req[7u + 17u * 4u + 5u];
  uint32_t pos = 7u;
  for (uint32_t t = 0x10u; t <= 0x20u; ++t) {
    if (t == 0x11u || t == 0x16u) continue;
    if (!(mask & (1u << (t - 0x10u)))) continue;
    req[pos++] = static_cast<uint8_t>(t);
    req[pos++] = 1u;
    req[pos++] = 0u;
    req[pos++] = 1u;
  }
  if (mask & ZIJIN_NAS_BIT_REJECT) {
    req[pos++] = 0x21u;
    req[pos++] = 2u;
    req[pos++] = 0u;
    req[pos++] = 1u;
    req[pos++] = 0u;
  }
  if (pos == 7u) return;
  const uint16_t txn = zijin_nas_next_int_txn(o);
  req[0] = 0u;
  cbq_wr16(req + 1, txn);
  cbq_wr16(req + 3, ZIJIN_NAS_REG_IND);
  cbq_wr16(req + 5, pos - 7u);
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, pos) && is_init)
    o.init_reg_txn = txn;
}

static uint16_t zijin_nas_mode_pref_target(uint16_t cur_mode)
{
  static int parsed;
  static int explicit_val;
  static uint32_t boot_mode;
  static int enable_5g = 1;
  if (!parsed) {
    parsed = 1;
    explicit_val = PE_parse_boot_argn("modem_mode_pref", &boot_mode, sizeof boot_mode) ? 1 : 0;
    uint32_t nr_val = 1u;
    if (PE_parse_boot_argn("modem_5g", &nr_val, sizeof nr_val))
      enable_5g = nr_val != 0u ? 1 : 0;
  }
  if (explicit_val) return boot_mode ? static_cast<uint16_t>(boot_mode & 0xffffu) : 0u;
  if (enable_5g && (cur_mode & 0x0010u) != 0u && (cur_mode & 0x0040u) == 0u)
    return static_cast<uint16_t>(cur_mode | 0x0040u);
  return 0u;
}

static void zijin_nas_send_pref_query(uint8_t sub)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.local_port) return;
  const uint16_t txn = zijin_nas_next_int_txn(o);
  const uint8_t req[7] = {
    0u,
    static_cast<uint8_t>(txn & 0xffu), static_cast<uint8_t>(txn >> 8),
    static_cast<uint8_t>(ZIJIN_NAS_GET_SYS_SEL_PREF & 0xffu),
    static_cast<uint8_t>(ZIJIN_NAS_GET_SYS_SEL_PREF >> 8),
    0u, 0u
  };
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, sizeof req))
    o.init_pref_txn = txn;
}

static void zijin_nas_send_mode_unlock(uint8_t sub, uint16_t target_mode, uint8_t next_stage)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.local_port) return;
  const uint16_t txn = zijin_nas_next_int_txn(o);
  uint8_t req[24];
  uint32_t pos = 7u;
  req[pos++] = 0x11u; req[pos++] = 2u; req[pos++] = 0u;
  req[pos++] = static_cast<uint8_t>(target_mode & 0xffu);
  req[pos++] = static_cast<uint8_t>(target_mode >> 8);
  if (o.host_sa_dis_valid && o.host_sa_dis <= 2u) {
    req[pos++] = 0x2eu; req[pos++] = 4u; req[pos++] = 0u;
    cbd_wr32(req + pos, o.host_sa_dis);
    pos += 4u;
  }
  req[pos++] = 0x17u; req[pos++] = 1u; req[pos++] = 0u; req[pos++] = 0u;
  req[0] = 0u;
  cbq_wr16(req + 1u, txn);
  cbq_wr16(req + 3u, ZIJIN_NAS_SET_SYS_SEL_PREF);
  cbq_wr16(req + 5u, pos - 7u);
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, pos)) {
    o.init_mode_txn = txn;
    o.unlock_target_mode = target_mode;
    o.mode_unlock_stage = next_stage;
  }
}

static void zijin_nas_maybe_unlock_mode(uint8_t sub)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.pref_valid || o.host_set_mode_pref || o.host_5g_mode == 1u || o.init_mode_txn || o.mode_unlock_count >= 4u) return;
  const uint16_t target = zijin_nas_mode_pref_target(o.pref_mode);
  if (target && target != o.pref_mode) {
    o.mode_unlock_count++;
    zijin_nas_send_mode_unlock(sub, target, 1u);
  }
}

static void zijin_nas_send_init_queries(uint8_t sub)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (!o.local_port) return;
  zijin_nas_send_pref_query(sub);
  const uint16_t txn = zijin_nas_next_int_txn(o);
  const uint8_t req[7] = {
    0u,
    static_cast<uint8_t>(txn & 0xffu), static_cast<uint8_t>(txn >> 8),
    static_cast<uint8_t>(ZIJIN_NAS_GET_SYS_INFO & 0xffu),
    static_cast<uint8_t>(ZIJIN_NAS_GET_SYS_INFO >> 8),
    0u, 0u
  };
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, sizeof req))
    o.init_sysinfo_txn = txn;
}

static void bb_nas_mux_ensure_owner(uint8_t sub)
{
  if (sub >= 2u || !bb_send) return;
  const struct cbq_server *srv = cbq_server_find(&bb_qmux, ZIJIN_NAS_SVC);
  if (!srv) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (o.node == srv->node && o.port == srv->port) {
    if (o.state == ZNAS_BACKOFF) {
      if (static_cast<int32_t>(bb_now_ms() - o.bind_backoff_until) < 0)
        return;
      o.bind_attempts = 0;
      o.bind_timeout_logged = 0;
      o.bind_backoff_until = 0;
      o.init_reg_fallback = 0;
      zijin_nas_send_bind(sub);
      return;
    }
    if (o.state != ZNAS_IDLE) return;
  }
  if (o.local_port && (o.node != srv->node || o.port != srv->port))
    zijin_nas_owner_release(sub);
  if (!o.local_port) {
    const int slot = cbq_client_alloc(&bb_qmux, CBQ_INTERNAL, ZIJIN_NAS_SVC);
    if (slot < 0) return;
    o.local_port = CBQ_PORT_BASE + static_cast<uint32_t>(slot);
  }
  o.node = srv->node;
  o.port = srv->port;
  o.bind_attempts = 0;
  o.bind_timeout_logged = 0;
  o.bind_backoff_until = 0;
  o.init_reg_fallback = 0;
  zijin_nas_send_bind(sub);
}

static void zijin_nas_push_one_ind(uint8_t host_channel, uint8_t host_cid, const uint8_t *sdu, uint32_t len)
{
  if (!len || CBQ_HDR + len > sizeof bb_out) return;
  cbq_frame_header(bb_out, len, ZIJIN_NAS_SVC, host_cid);
  memcpy(bb_out + CBQ_HDR, sdu, len);
  bb_push(host_channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, CBQ_HDR + len);
}

static void bb_nas_mux_push_cached_to_client(uint8_t sub, uint32_t host_slot, uint32_t want_mask)
{
  if (sub >= 2u || host_slot >= CBQ_MAX_CLIENTS) return;
  const struct cbq_client &cl = bb_qmux.client[host_slot];
  if (!cl.used || cl.service != ZIJIN_NAS_SVC || cl.channel >= CBQ_CHANNELS) return;
  const ZijinNasOwner &o = zijin_nas_owners[sub];
  if ((want_mask & ZIJIN_NAS_BIT_SYSINFO) && o.last_sysinfo_len)
    zijin_nas_push_one_ind(cl.channel, cl.cid, o.last_sysinfo, o.last_sysinfo_len);
  if ((want_mask & ZIJIN_NAS_BIT_SIGINFO) && o.last_siginfo_len)
    zijin_nas_push_one_ind(cl.channel, cl.cid, o.last_siginfo, o.last_siginfo_len);
  if ((want_mask & ZIJIN_NAS_BIT_SERVING) && o.last_serving_len)
    zijin_nas_push_one_ind(cl.channel, cl.cid, o.last_serving, o.last_serving_len);
  if ((want_mask & ZIJIN_NAS_BIT_OPNAME) && o.last_opname_len)
    zijin_nas_push_one_ind(cl.channel, cl.cid, o.last_opname, o.last_opname_len);
}

static void zijin_nas_push_ims_pref_to_client(uint8_t sub, uint32_t host_slot)
{
  if (!bb_ims_enabled() || sub >= 2u || host_slot >= CBQ_MAX_CLIENTS) return;
  if (!bb_ims_pref_sub_on[host_slot] || !bb_ims_pref[sub].valid) return;
  const struct cbq_client &cl = bb_qmux.client[host_slot];
  if (!cl.used || cl.service != ZIJIN_NAS_SVC || cl.channel >= CBQ_CHANNELS) return;
  if (cl.channel != bb_ims_pref_sub_ch[host_slot] || cl.cid != bb_ims_pref_sub_cid[host_slot]) return;
  uint8_t ind[32];
  const uint32_t ind_len = xigua_nas_ims_pref_build_ind(bb_ims_pref[sub].radio_if, bb_ims_pref[sub].mask, ind, sizeof ind);
  if (ind_len) {
    zijin_nas_push_one_ind(cl.channel, cl.cid, ind, ind_len);
    printf("ZIJIN IMS push: sub=%u cid=%u rat=0x%x mask=0x%llx\n",
           sub, cl.cid, unsigned(bb_ims_pref[sub].radio_if),
           static_cast<unsigned long long>(bb_ims_pref[sub].mask));
  }
}

static void bb_nas_mux_dispatch_ready(uint8_t sub, uint32_t host_slot, uint8_t host_channel, uint8_t host_cid,
                                      const uint8_t *sdu, uint32_t len)
{
  if (sub >= 2u || host_slot >= CBQ_MAX_CLIENTS) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  ZijinNasHost &h = zijin_nas_hosts[host_slot];
  const uint16_t msg = cbd_rd16(sdu + 3);
  const uint16_t host_txn = cbd_rd16(sdu + 1);

  if (msg == ZIJIN_NAS_BIND_SUB) {
    h.sub = sub;
    h.explicit_bind = 1;
    zijin_nas_reply(host_channel, host_cid, sdu, 0u);
    zijin_nas_push_ims_pref_to_client(sub, host_slot);
    return;
  }

  if (msg == ZIJIN_NAS_REG_IND) {
    if (zijin_nas_reg03_logs < 32u) {
      zijin_nas_reg03_logs++;
      char buf[160];
      zijin_nas_format_tlvs(sdu, len, buf, sizeof buf);
      printf("ZIJIN NAS reg03: sub=%u cid=%u tlvs=%s\n", sub, host_cid, buf);
    }
    uint32_t added_mask = 0;
    bool want_ims_pref = false;
    const uint32_t end = (7u + cbd_rd16(sdu + 5) <= len) ? 7u + cbd_rd16(sdu + 5) : len;
    for (uint32_t at = 7u; at + 3u <= end;) {
      const uint32_t t = sdu[at];
      const uint32_t z = cbd_rd16(sdu + at + 1);
      if (z > end - (at + 3u)) break;
      const uint8_t *v = sdu + at + 3;
      if (z >= 1u && zijin_nas_std_reg_tlv(t, z, v[0])) {
        const uint32_t bit = 1u << (t - 0x10u);
        if (v[0] == 1u) {
          h.reg_mask |= bit;
          added_mask |= bit;
          if (t == 0x13u) h.serving_disabled = 0;
          if (t == 0x19u) h.want_signal = 1;
          if (t == 0x10u) h.want_syspref = 1;
        } else {
          h.reg_mask &= ~bit;
          if (t == 0x13u) h.serving_disabled = 1;
        }
      } else if (t == 0x21u && z == 2u && v[0] <= 1u) {
        if (v[0] == 1u) {
          h.reg_mask |= ZIJIN_NAS_BIT_REJECT;
          added_mask |= ZIJIN_NAS_BIT_REJECT;
        } else {
          h.reg_mask &= ~ZIJIN_NAS_BIT_REJECT;
        }
      } else if (t == XIGUA_NAS_REG_IMS_PREF_TLV && z >= 1u && v[0] != 0u) {
        want_ims_pref = true;
      }
      at += 3u + z;
    }
    const uint32_t need_mpss = added_mask & ~o.reg_mask;
    if (need_mpss) {
      o.reg_mask |= need_mpss;
      bb_nas_mux_send_reg_mask(sub, need_mpss, false);
    }
    zijin_nas_reply(host_channel, host_cid, sdu, 0u);
    if (added_mask) bb_nas_mux_push_cached_to_client(sub, host_slot, added_mask);
    if (want_ims_pref) zijin_nas_push_ims_pref_to_client(sub, host_slot);
    return;
  }

  if (msg == ZIJIN_NAS_GET_SIG_INFO || msg == ZIJIN_NAS_CONFIG_SIG_INFO2)
    h.want_signal = 1;
  if (msg == ZIJIN_NAS_SET_SYS_SEL_PREF || msg == ZIJIN_NAS_GET_SYS_SEL_PREF)
    h.want_syspref = 1;

  if (len > ZIJIN_NAS_MAX_REQ) {
    zijin_nas_reply(host_channel, host_cid, sdu, CBQ_ERR_NOT_SUPPORTED);
    return;
  }

  if (msg == ZIJIN_NAS_SET_SYS_SEL_PREF)
    zijin_nas_log_req33(sub, host_cid, sdu, len, false);

  int free_idx = -1;
  for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
    if (!zijin_nas_relays[i].used) {
      free_idx = static_cast<int>(i);
      break;
    }
  }
  const uint16_t modem_txn = free_idx >= 0 ? zijin_nas_next_relay_txn() : 0u;
  if (free_idx < 0 || !modem_txn) {
    zijin_nas_reply(host_channel, host_cid, sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
    return;
  }
  memcpy(zijin_nas_req_buf, sdu, len);
  cbq_wr16(zijin_nas_req_buf + 1, modem_txn);
  if (!zijin_nas_tx(o.local_port, o.node, o.port, zijin_nas_req_buf, len)) {
    zijin_nas_reply(host_channel, host_cid, sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
    return;
  }
  ZijinNasRelay &rel = zijin_nas_relays[free_idx];
  rel.used = 1u;
  rel.sub = sub;
  rel.host_channel = host_channel;
  rel.host_cid = host_cid;
  rel.host_slot = static_cast<uint16_t>(host_slot);
  rel.host_txn = host_txn;
  rel.modem_txn = modem_txn;
  rel.msg_id = msg;
  rel.sent_ms = bb_now_ms();
  o.relayed++;
}

static int bb_nas_mux_host_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != ZIJIN_NAS_SVC) return 0;
  if (r.local_port < CBQ_PORT_BASE || r.local_port >= CBQ_PORT_BASE + CBQ_MAX_CLIENTS ||
      !cbd_sdu_ok(sdu, r.len) || sdu[0] != CBQ_QMI_REQUEST) {
    zijin_nas_reply(r.channel, r.cid, sdu, CBQ_ERR_MALFORMED_MESSAGE);
    return 1;
  }
  const uint32_t host_slot = r.local_port - CBQ_PORT_BASE;
  if (cbd_rd16(sdu + 3) == ZIJIN_NAS_DISABLE_ICCID_REQ) {
    uint32_t vlen = 0;
    const uint8_t *v = cbd_find(sdu, r.len, 0x10u, &vlen);
    zijin_nas_reply(r.channel, r.cid, sdu, 0u);
    uint8_t ind_tlv[72];
    uint32_t ind_tlen = 0;
    if (v && vlen <= 64u) ind_tlen = cbd_tlv(ind_tlv, sizeof ind_tlv, 0x10u, v, vlen);
    const uint32_t n = cbq_private_indication(ZIJIN_NAS_DISABLE_ICCID_IND, ZIJIN_NAS_SVC, r.cid,
                                              ind_tlen ? ind_tlv : nullptr, ind_tlen,
                                              bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    printf("ZIJIN NAS mux: disable-iccid 0xeb answered + 0xec ind (cid=%u tlv10=%u)\n", r.cid, vlen);
    return 1;
  }
  uint8_t sub = bb_nas_mux_client_sub(host_slot);
  if (cbd_rd16(sdu + 3) == ZIJIN_NAS_BIND_SUB) {
    uint32_t vlen = 0;
    const uint8_t *v = cbd_find(sdu, r.len, 0x01u, &vlen);
    if (!v || vlen != 1u || v[0] > 1u) {
      zijin_nas_reply(r.channel, r.cid, sdu, CBQ_ERR_NOT_SUPPORTED);
      return 1;
    }
    sub = v[0];
    zijin_nas_hosts[host_slot].sub = sub;
    zijin_nas_hosts[host_slot].explicit_bind = 1u;
    zijin_nas_host_seen = 1u;
    bb_nas_mux_ensure_owner(sub);
    zijin_nas_reply(r.channel, r.cid, sdu, 0u);
    zijin_nas_push_ims_pref_to_client(sub, host_slot);
    return 1;
  }
  uint32_t filt_err = 0u;
  if (zijin_nas_is_apple_filtered(sdu, r.len, &filt_err)) {
    zijin_nas_reply(r.channel, r.cid, sdu, filt_err);
    return 1;
  }
  const uint8_t *tx_sdu = sdu;
  uint32_t tx_len = r.len;
  uint8_t san[512];
  if (cbd_rd16(sdu + 3) == ZIJIN_NAS_SET_SYS_SEL_PREF) {
    uint32_t san_len = 0u;
    bool stripped_any = false, has_a5 = false, has_2e = false;
    uint8_t a5_val = 0u;
    uint32_t val_2e = 0u;
    uint32_t orig_t11_len = 0u;
    const bool orig_has_mode = (cbd_find(sdu, r.len, 0x11u, &orig_t11_len) != nullptr);
    if (zijin_nas_sanitize_req33(sdu, r.len, san, sizeof san, &san_len, &stripped_any,
                                 &has_a5, &a5_val, &has_2e, &val_2e)) {
      ZijinNasOwner &o = zijin_nas_owners[sub];
      if (has_2e) {
        if (val_2e <= 2u) {
          o.host_sa_dis_valid = 1u;
          o.host_sa_dis = val_2e;
        }
        if ((o.host_5g_mode == 1u || val_2e > 2u) && !has_a5) {
          uint32_t t2e_len = 0u, t17_len = 0u;
          if (san_len == 18u &&
              cbd_find(san, san_len, 0x2eu, &t2e_len) != nullptr &&
              cbd_find(san, san_len, 0x17u, &t17_len) != nullptr) {
            zijin_nas_log_req33(sub, r.cid, sdu, r.len, true);
            zijin_nas_reply(r.channel, r.cid, sdu, 0u);
            return 1;
          }
        }
      }
      if (has_a5) {
        o.host_5g_mode = (a5_val == 0u) ? 1u : 2u;
        if (san_len == 7u) {
          const uint16_t base_mode = o.pref_valid ? o.pref_mode : (sub == 0u ? 0x0018u : 0x0010u);
          if (a5_val == 0u) {
            const uint16_t target_mode = static_cast<uint16_t>(base_mode & ~0x0040u);
            san[7] = 0x11u; san[8] = 2u; san[9] = 0u;
            san[10] = static_cast<uint8_t>(target_mode & 0xffu);
            san[11] = static_cast<uint8_t>(target_mode >> 8);
            san[12] = 0x17u; san[13] = 1u; san[14] = 0u; san[15] = 0u;
            san_len = 16u;
            printf("ZIJIN NAS req33: sub=%u cid=%u translate a5=0 -> mode=0x%x\n",
                   sub, r.cid, unsigned(target_mode));
          } else {
            const uint16_t target_mode = (base_mode & 0x0010u) ? static_cast<uint16_t>(base_mode | 0x0040u) : base_mode;
            const uint32_t nr_dis = (o.host_sa_dis_valid && o.host_sa_dis <= 2u) ? o.host_sa_dis : 0u;
            san[7] = 0x11u; san[8] = 2u; san[9] = 0u;
            san[10] = static_cast<uint8_t>(target_mode & 0xffu);
            san[11] = static_cast<uint8_t>(target_mode >> 8);
            san[12] = 0x2eu; san[13] = 4u; san[14] = 0u;
            cbd_wr32(san + 15u, nr_dis);
            san[19] = 0x17u; san[20] = 1u; san[21] = 0u; san[22] = 0u;
            san_len = 23u;
            printf("ZIJIN NAS req33: sub=%u cid=%u translate a5=%u -> mode=0x%x nr_dis=%u\n",
                   sub, r.cid, unsigned(a5_val), unsigned(target_mode), nr_dis);
          }
          cbq_wr16(san + 5u, san_len - 7u);
        }
      }
      if (!has_a5 && san_len == 7u) {
        zijin_nas_log_req33(sub, r.cid, sdu, r.len, true);
        zijin_nas_reply(r.channel, r.cid, sdu, 0u);
        return 1;
      }
      tx_sdu = san;
      tx_len = san_len;
      if (orig_has_mode)
        o.host_set_mode_pref = 1u;
    }
  }
  zijin_nas_host_seen = 1u;
  bb_nas_mux_ensure_owner(sub);
  if (zijin_nas_owners[sub].state == ZNAS_READY) {
    bb_nas_mux_dispatch_ready(sub, host_slot, r.channel, r.cid, tx_sdu, tx_len);
    return 1;
  }
  if (zijin_nas_owners[sub].state == ZNAS_BACKOFF) {
    zijin_nas_reply(r.channel, r.cid, sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
    return 1;
  }
  if (tx_len <= sizeof zijin_nas_waitq[0].sdu) {
    for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
      if (!zijin_nas_waitq[i].used) {
        ZijinNasWait &w = zijin_nas_waitq[i];
        w.used = 1u;
        w.sub = sub;
        w.host_channel = r.channel;
        w.host_cid = r.cid;
        w.host_slot = static_cast<uint16_t>(host_slot);
        w.len = static_cast<uint16_t>(tx_len);
        w.queued_ms = bb_now_ms();
        memcpy(w.sdu, tx_sdu, tx_len);
        return 1;
      }
    }
  }
  zijin_nas_reply(r.channel, r.cid, sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
  return 1;
}

static void bb_nas_mux_flush_waitq(uint8_t sub)
{
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
    ZijinNasWait &w = zijin_nas_waitq[i];
    if (!w.used || w.sub != sub) continue;
    w.used = 0u;
    if (w.host_slot >= CBQ_MAX_CLIENTS) continue;
    const struct cbq_client &cl = bb_qmux.client[w.host_slot];
    if (!cl.used || cl.service != ZIJIN_NAS_SVC || cl.channel != w.host_channel || cl.cid != w.host_cid)
      continue;
    bb_nas_mux_dispatch_ready(sub, w.host_slot, w.host_channel, w.host_cid, w.sdu, w.len);
  }
}

static void bb_nas_mux_fanout_ind(uint8_t sub, const uint8_t *sdu, uint32_t size)
{
  if (sub >= 2u || CBQ_HDR + size > sizeof bb_out) return;
  const uint16_t msg = cbd_rd16(sdu + 3);
  bool any_opname_sub = false;
  if (msg == ZIJIN_NAS_OPNAME_IND) {
    for (uint32_t slot = 0; slot < CBQ_MAX_CLIENTS; ++slot) {
      const struct cbq_client &cl = bb_qmux.client[slot];
      if (!cl.used || cl.service != ZIJIN_NAS_SVC || cl.channel >= CBQ_CHANNELS || zijin_nas_hosts[slot].sub != sub)
        continue;
      if (zijin_nas_hosts[slot].reg_mask & ZIJIN_NAS_BIT_OPNAME) {
        any_opname_sub = true;
        break;
      }
    }
  }
  for (uint32_t slot = 0; slot < CBQ_MAX_CLIENTS; ++slot) {
    const struct cbq_client &cl = bb_qmux.client[slot];
    if (!cl.used || cl.service != ZIJIN_NAS_SVC || cl.channel >= CBQ_CHANNELS) continue;
    if (zijin_nas_hosts[slot].sub != sub) continue;
    const ZijinNasHost &h = zijin_nas_hosts[slot];
    bool deliver = true;
    switch (msg) {
    case ZIJIN_NAS_SERVING_SYS_IND:
      deliver = !h.serving_disabled;
      break;
    case ZIJIN_NAS_SYS_INFO_IND:
      deliver = (h.reg_mask & ZIJIN_NAS_BIT_SYSINFO) != 0;
      break;
    case ZIJIN_NAS_SIG_INFO_IND:
      deliver = (h.reg_mask & ZIJIN_NAS_BIT_SIGINFO) != 0 || h.want_signal != 0;
      break;
    case ZIJIN_NAS_SYS_SEL_PREF_IND:
      deliver = (h.reg_mask & ZIJIN_NAS_BIT_SYSPREF) != 0 || h.want_syspref != 0;
      break;
    case ZIJIN_NAS_OPNAME_IND:
      deliver = !any_opname_sub || (h.reg_mask & ZIJIN_NAS_BIT_OPNAME) != 0;
      break;
    case ZIJIN_NAS_RF_BAND_INFO_IND:
      deliver = (h.reg_mask & ZIJIN_NAS_BIT_20) != 0;
      break;
    case ZIJIN_NAS_NET_REJECT_IND:
      deliver = (h.reg_mask & ZIJIN_NAS_BIT_REJECT) != 0;
      break;
    default:
      deliver = true;
      break;
    }
    if (!deliver) continue;
    zijin_nas_push_one_ind(cl.channel, cl.cid, sdu, size);
  }
}

static void bb_nas_mux_query_plmn(uint8_t sub, uint16_t mcc, uint16_t mnc, uint8_t pcs)
{
  if (sub >= 2u) return;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  if (o.state != ZNAS_READY || !o.local_port) return;
  if (o.plmn_queried && o.plmn_mcc == mcc && o.plmn_mnc == mnc && o.plmn_pcs == pcs) return;
  uint8_t req[32];
  const uint16_t txn = zijin_nas_next_int_txn(o);
  const unsigned n = qcom_nas_build_plmn_name_req(txn, mcc, mnc, pcs, req, sizeof req);
  if (!n) return;
  if (zijin_nas_tx(o.local_port, o.node, o.port, req, n)) {
    o.plmn_mcc = mcc;
    o.plmn_mnc = mnc;
    o.plmn_pcs = pcs;
    o.plmn_txn = txn;
    o.plmn_queried = 1u;
  }
}

static void bb_nas_mux_observe_sysinfo(uint8_t sub, const uint8_t *sdu, uint32_t size)
{
  if (sub < 2u && bb_ims_enabled() && xigua_nas_ims_pref_observe_sysinfo(&bb_ims_pref[sub], sdu, size)) {
    printf("ZIJIN IMS pref: sub=%u rat=0x%x mask=0x%llx lte=%u/%u nr=%u/%u\n",
           sub, unsigned(bb_ims_pref[sub].radio_if),
           static_cast<unsigned long long>(bb_ims_pref[sub].mask),
           unsigned(bb_ims_pref[sub].lte_service), unsigned(bb_ims_pref[sub].lte_vops),
           unsigned(bb_ims_pref[sub].nr_service), unsigned(bb_ims_pref[sub].nr_vops));
    bb_nas_emit_ims_pref_ind(sub);
  }
  uint16_t mcc = 0, mnc = 0;
  uint8_t pcs = 0;
  if (qcom_nas_extract_plmn(sdu, size, &mcc, &mnc, &pcs)) {
    bb_nas_mux_query_plmn(sub, mcc, mnc, pcs);
    if (sub < 2u && bb_act_known && !zijin_act_plmn_reemit[sub] && bb_iccid_known[sub]) {
      zijin_act_plmn_reemit[sub] = 1u;
      bb_activation_indicate(true);
      printf("ZIJIN NAS mux: slot %u PLMN registered, re-emitted activation indication\n", sub + 1u);
    }
  } else if (sub < 2u) {
    ZijinNasOwner &o = zijin_nas_owners[sub];
    o.plmn_queried = 0u;
    o.plmn_mcc = 0u;
    o.plmn_mnc = 0u;
    o.plmn_pcs = 0u;
    o.last_opname_len = 0u;
  }
}

static int bb_nas_mux_qrtr(uint32_t dst_port, const uint8_t *sdu, uint32_t size)
{
  uint8_t sub = 2u;
  for (uint8_t s = 0; s < 2u; ++s) {
    if (zijin_nas_owners[s].local_port && zijin_nas_owners[s].local_port == dst_port) {
      sub = s;
      break;
    }
  }
  if (sub >= 2u) return 0;
  if (!cbd_sdu_ok(sdu, size)) return 1;
  ZijinNasOwner &o = zijin_nas_owners[sub];
  const uint8_t type = sdu[0];
  const uint16_t txn = cbd_rd16(sdu + 1);
  const uint16_t msg = cbd_rd16(sdu + 3);

  if (type == CBQ_QMI_INDICATION) {
    o.inds++;
    const uint8_t *ind_sdu = sdu;
    if (msg == ZIJIN_NAS_SYS_INFO_IND && size <= sizeof o.last_sysinfo) {
      memcpy(o.last_sysinfo, sdu, size);
      o.last_sysinfo_len = size;
      (void)xigua_nas_ims_pref_promote_nr_vops(o.last_sysinfo, o.last_sysinfo_len);
      ind_sdu = o.last_sysinfo;
    } else if (msg == ZIJIN_NAS_SERVING_SYS_IND && size <= sizeof o.last_serving) {
      memcpy(o.last_serving, sdu, size);
      o.last_serving_len = size;
    } else if (msg == ZIJIN_NAS_SIG_INFO_IND && size <= sizeof o.last_siginfo) {
      memcpy(o.last_siginfo, sdu, size);
      o.last_siginfo_len = size;
    } else if (msg == ZIJIN_NAS_OPNAME_IND && size <= sizeof o.last_opname) {
      memcpy(o.last_opname, sdu, size);
      o.last_opname_len = size;
    }
    if (msg == ZIJIN_NAS_SYS_INFO_IND) {
      zijin_nas_observe_sysinfo_diag(sub, ind_sdu, size);
      bb_nas_mux_observe_sysinfo(sub, ind_sdu, size);
    } else if (msg == ZIJIN_NAS_SYS_SEL_PREF_IND) {
      zijin_nas_observe_syspref(sub, ind_sdu, size);
      zijin_nas_maybe_unlock_mode(sub);
    } else if (msg == ZIJIN_NAS_NET_REJECT_IND) {
      zijin_nas_observe_reject(sub, ind_sdu, size);
    }
    bb_nas_mux_fanout_ind(sub, ind_sdu, size);
    return 1;
  }

  if (type == CBQ_QMI_RESPONSE) {
    if (txn < ZIJIN_NAS_RELAY_TXN_BASE) {
      if (msg == ZIJIN_NAS_BIND_SUB && txn == o.bind_txn) {
        const uint32_t err = cbd_error(sdu, size);
        if (!err) {
          printf("ZIJIN NAS mux: owner sub=%u bound slot=%u err=0x0\n",
                 sub, o.local_port - CBQ_PORT_BASE);
          o.state = ZNAS_READY;
          o.bind_retry_after = 0u;
          o.reg_mask = ZIJIN_NAS_INIT_MASK_FULL;
          bb_nas_mux_send_reg_mask(sub, o.reg_mask, true);
          zijin_nas_send_init_queries(sub);
          bb_nas_mux_flush_waitq(sub);
        } else if (o.bind_attempts < ZIJIN_NAS_BIND_MAX_ATTEMPTS) {
          printf("ZIJIN NAS mux: owner sub=%u bind err=0x%x (attempt %u), retrying\n",
                 sub, err, o.bind_attempts);
          o.bind_retry_after = bb_now_ms() + ZIJIN_NAS_BIND_RETRY_MS;
        } else {
          zijin_nas_enter_backoff(sub, "error", err);
        }
      } else if (msg == ZIJIN_NAS_REG_IND && txn == o.init_reg_txn) {
        const uint32_t err = cbd_error(sdu, size);
        printf("ZIJIN NAS mux: owner sub=%u init-reg err=0x%x mask=0x%x\n", sub, err, o.reg_mask);
        if (err && !o.init_reg_fallback) {
          o.init_reg_fallback = 1u;
          o.reg_mask = ZIJIN_NAS_INIT_MASK_MIN;
          bb_nas_mux_send_reg_mask(sub, o.reg_mask, true);
        }
      } else if (msg == ZIJIN_NAS_GET_SYS_SEL_PREF && txn == o.init_pref_txn) {
        if (!cbd_error(sdu, size)) {
          zijin_nas_observe_syspref(sub, sdu, size);
          zijin_nas_maybe_unlock_mode(sub);
        }
      } else if (msg == ZIJIN_NAS_SET_SYS_SEL_PREF && txn == o.init_mode_txn) {
        const uint32_t err = cbd_error(sdu, size);
        printf("ZIJIN NAS mux: owner sub=%u unlock-mode 0x%x->0x%x err=0x%x\n",
               sub, unsigned(o.pref_mode), unsigned(o.unlock_target_mode), err);
        o.init_mode_txn = 0u;
        if (!err) {
          o.mode_unlock_stage = 2u;
          zijin_nas_send_pref_query(sub);
        } else if (o.mode_unlock_stage == 1u && o.unlock_target_mode == 0x005cu) {
          zijin_nas_send_mode_unlock(sub, 0x001cu, 2u);
        } else {
          o.mode_unlock_stage = 2u;
        }
      } else if (msg == ZIJIN_NAS_GET_SYS_INFO && txn == o.init_sysinfo_txn) {
        if (!cbd_error(sdu, size)) {
          zijin_nas_observe_sysinfo_diag(sub, sdu, size);
          bb_nas_mux_observe_sysinfo(sub, sdu, size);
        }
      } else if (msg == ZIJIN_NAS_GET_PLMN_NAME && txn == o.plmn_txn) {
        uint8_t ind[sizeof o.last_opname];
        QcomNasPlmnNameParts parts = {};
        const unsigned ind_len = qcom_nas_build_opname_ind_from_plmn_resp(sdu, size, ind, sizeof ind, &parts);
        if (ind_len > 7u && ind_len <= sizeof o.last_opname) {
          memcpy(o.last_opname, ind, ind_len);
          o.last_opname_len = ind_len;
          bb_nas_mux_fanout_ind(sub, o.last_opname, o.last_opname_len);
        }
      }
      return 1;
    }

    for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
      ZijinNasRelay &rel = zijin_nas_relays[i];
      if (!rel.used || rel.sub != sub || rel.modem_txn != txn) continue;
      if (rel.host_slot < CBQ_MAX_CLIENTS && CBQ_HDR + size <= sizeof bb_out) {
        const struct cbq_client &cl = bb_qmux.client[rel.host_slot];
        if (cl.used && cl.service == ZIJIN_NAS_SVC && cl.channel == rel.host_channel && cl.cid == rel.host_cid) {
          const uint8_t *rsp_sdu = sdu;
          if (msg == ZIJIN_NAS_GET_SYS_INFO && !cbd_error(sdu, size) && size <= sizeof zijin_nas_sysinfo_rsp_buf) {
            memcpy(zijin_nas_sysinfo_rsp_buf, sdu, size);
            (void)xigua_nas_ims_pref_promote_nr_vops(zijin_nas_sysinfo_rsp_buf, size);
            rsp_sdu = zijin_nas_sysinfo_rsp_buf;
          }
          cbq_frame_header(bb_out, size, ZIJIN_NAS_SVC, rel.host_cid);
          memcpy(bb_out + CBQ_HDR, rsp_sdu, size);
          cbq_wr16(bb_out + CBQ_HDR + 1, rel.host_txn);
          bb_push(rel.host_channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, CBQ_HDR + size);
          o.ok++;
          if (msg == ZIJIN_NAS_SET_SYS_SEL_PREF && zijin_nas_rsp33_logs < 96u) {
            zijin_nas_rsp33_logs++;
            printf("ZIJIN NAS rsp33: sub=%u cid=%u err=0x%x\n", sub, rel.host_cid, cbd_error(sdu, size));
          }
          if ((msg == XIGUA_NAS_UPDATE_IMS_STATUS || msg == XIGUA_NAS_IMS_SUB_CHANGE ||
               msg == XIGUA_NAS_SET_IMS_PROC_TYPE) && zijin_nas_ims_rsp_logs < 64u) {
            zijin_nas_ims_rsp_logs++;
            printf("ZIJIN IMS rsp: sub=%u cid=%u msg=0x%x err=0x%x\n",
                   sub, rel.host_cid, msg, cbd_error(sdu, size));
          }
          if (msg == ZIJIN_NAS_GET_SYS_INFO && !cbd_error(rsp_sdu, size)) {
            zijin_nas_observe_sysinfo_diag(sub, rsp_sdu, size);
            bb_nas_mux_observe_sysinfo(sub, rsp_sdu, size);
          } else if (msg == ZIJIN_NAS_GET_SYS_SEL_PREF && !cbd_error(sdu, size)) {
            zijin_nas_observe_syspref(sub, sdu, size);
          }
        }
      }
      rel.used = 0u;
      break;
    }
    return 1;
  }

  return 1;
}

static void bb_nas_mux_on_ctl(uint32_t qmux_ch, const uint8_t *ctl_sdu, const struct cbq_result &r)
{
  const uint16_t ctl_id = cbq_rd16(ctl_sdu + 2);
  if (ctl_id == CBQ_CTL_GET_CLIENT_ID && r.service == ZIJIN_NAS_SVC &&
      r.local_port >= CBQ_PORT_BASE && r.local_port < CBQ_PORT_BASE + CBQ_MAX_CLIENTS) {
    zijin_nas_clear_host_slot(r.local_port - CBQ_PORT_BASE);
    zijin_nas_host_seen = 1u;
    bb_nas_mux_ensure_owner(0u);
    bb_nas_mux_ensure_owner(1u);
  } else if (ctl_id == CBQ_CTL_RELEASE_CLIENT_ID && r.service == ZIJIN_NAS_SVC &&
             r.local_port >= CBQ_PORT_BASE && r.local_port < CBQ_PORT_BASE + CBQ_MAX_CLIENTS) {
    zijin_nas_clear_host_slot(r.local_port - CBQ_PORT_BASE);
  } else if (ctl_id == CBQ_CTL_SYNC) {
    for (uint32_t slot = 0; slot < CBQ_MAX_CLIENTS; ++slot) {
      const struct cbq_client &cl = bb_qmux.client[slot];
      if (!cl.used || (cl.channel == qmux_ch && cl.service == ZIJIN_NAS_SVC))
        zijin_nas_clear_host_slot(slot);
    }
    for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
      if (zijin_nas_relays[i].used && zijin_nas_relays[i].host_channel == qmux_ch)
        zijin_nas_relays[i].used = 0u;
    }
    for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
      if (zijin_nas_waitq[i].used && zijin_nas_waitq[i].host_channel == qmux_ch)
        zijin_nas_waitq[i].used = 0u;
    }
    if (bb_act_known && bb_act_channel == (qmux_ch ? CBH_QMUX2 : CBH_QMUX1)) {
      zijin_act_first_sim_ms = 0u;
      zijin_act_reemit_stage = 0u;
      zijin_act_plmn_reemit[0] = 0u;
      zijin_act_plmn_reemit[1] = 0u;
    }
  }
}

static void bb_nas_mux_on_new_server(uint32_t service)
{
  if (service != ZIJIN_NAS_SVC || !zijin_nas_host_seen) return;
  for (uint8_t sub = 0; sub < 2u; ++sub) {
    ZijinNasOwner &o = zijin_nas_owners[sub];
    if (o.state == ZNAS_BACKOFF || o.state == ZNAS_IDLE) {
      o.bind_backoff_until = 0u;
      o.state = ZNAS_IDLE;
      bb_nas_mux_ensure_owner(sub);
    }
  }
}

static void bb_nas_mux_on_del_server(uint32_t service)
{
  if (service != ZIJIN_NAS_SVC) return;
  zijin_nas_owner_release(0u);
  zijin_nas_owner_release(1u);
  zijin_nas_host_seen = 0u;
  zijin_act_first_sim_ms = 0u;
  zijin_act_reemit_stage = 0u;
  zijin_act_plmn_reemit[0] = 0u;
  zijin_act_plmn_reemit[1] = 0u;
  bzero(zijin_nas_relays, sizeof zijin_nas_relays);
  bzero(zijin_nas_waitq, sizeof zijin_nas_waitq);
}

static void bb_nas_mux_poll(void)
{
  const uint32_t now = bb_now_ms();
  if (zijin_nas_host_seen && cbq_server_find(&bb_qmux, ZIJIN_NAS_SVC) && bb_send) {
    for (uint8_t sub = 0; sub < 2u; ++sub) {
      ZijinNasOwner &o = zijin_nas_owners[sub];
      if (o.state == ZNAS_IDLE) {
        bb_nas_mux_ensure_owner(sub);
      } else if (o.state == ZNAS_BINDING) {
        if (o.bind_retry_after && static_cast<int32_t>(now - o.bind_retry_after) >= 0 &&
            o.bind_attempts < ZIJIN_NAS_BIND_MAX_ATTEMPTS) {
          o.bind_retry_after = 0u;
          zijin_nas_send_bind(sub);
        } else if (!o.bind_retry_after && now - o.bind_sent_ms >= ZIJIN_NAS_BIND_TIMEOUT_MS) {
          if (o.bind_attempts < ZIJIN_NAS_BIND_MAX_ATTEMPTS) {
            zijin_nas_send_bind(sub);
          } else {
            zijin_nas_enter_backoff(sub, "timeout", 0u);
          }
        }
      } else if (o.state == ZNAS_BACKOFF &&
                 static_cast<int32_t>(now - o.bind_backoff_until) >= 0) {
        o.bind_attempts = 0;
        o.bind_timeout_logged = 0;
        o.bind_backoff_until = 0;
        o.init_reg_fallback = 0;
        zijin_nas_send_bind(sub);
      }
    }
  }
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
    ZijinNasWait &w = zijin_nas_waitq[i];
    if (!w.used || now - w.queued_ms < ZIJIN_NAS_BIND_TIMEOUT_MS) continue;
    if (w.host_slot < CBQ_MAX_CLIENTS) {
      const struct cbq_client &cl = bb_qmux.client[w.host_slot];
      if (cl.used && cl.service == ZIJIN_NAS_SVC && cl.channel == w.host_channel && cl.cid == w.host_cid)
        zijin_nas_reply(w.host_channel, w.host_cid, w.sdu, ZIJIN_NAS_ERR_INFO_UNAVAIL);
    }
    w.used = 0u;
  }
  for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) {
    ZijinNasRelay &rel = zijin_nas_relays[i];
    if (!rel.used) continue;
    const uint32_t timeout_ms = (rel.msg_id == ZIJIN_NAS_NET_SCAN || rel.msg_id == ZIJIN_NAS_NET_REG)
      ? ZIJIN_NAS_SCAN_TIMEOUT_MS : ZIJIN_NAS_RELAY_TIMEOUT_MS;
    if (now - rel.sent_ms < timeout_ms) continue;
    printf("ZIJIN NAS mux: relay timeout sub=%u cid=%u msg=0x%x host_txn=%u modem_txn=%u\n",
           rel.sub, rel.host_cid, rel.msg_id, rel.host_txn, rel.modem_txn);
    if (rel.host_slot < CBQ_MAX_CLIENTS) {
      const struct cbq_client &cl = bb_qmux.client[rel.host_slot];
      if (cl.used && cl.service == ZIJIN_NAS_SVC && cl.channel == rel.host_channel && cl.cid == rel.host_cid) {
        const uint32_t n = cbq_private_message(CBQ_QMI_RESPONSE, rel.host_txn, rel.msg_id,
                                               ZIJIN_NAS_SVC, rel.host_cid, CBQ_ERR_NOT_SUPPORTED,
                                               nullptr, 0, bb_out, sizeof bb_out);
        if (n) bb_push(rel.host_channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
      }
    }
    if (rel.sub < 2u) zijin_nas_owners[rel.sub].timed_out++;
    rel.used = 0u;
  }
  if (bb_act_known && (bb_iccid_known[0] || bb_iccid_known[1])) {
    if (!zijin_act_first_sim_ms) zijin_act_first_sim_ms = now ? now : 1u;
    if (zijin_act_reemit_stage == 0u && now - zijin_act_first_sim_ms >= 1500u) {
      zijin_act_reemit_stage = 1u;
      bb_activation_indicate(true);
      printf("ZIJIN NAS mux: deferred activation indication #1 (1500 ms)\n");
    } else if (zijin_act_reemit_stage == 1u && now - zijin_act_first_sim_ms >= 4000u) {
      zijin_act_reemit_stage = 2u;
      bb_activation_indicate(true);
      printf("ZIJIN NAS mux: deferred activation indication #2 (4000 ms)\n");
    }
  }
}

static bool bb_nas_mux_busy(void)
{
  if (bb_act_known && (bb_iccid_known[0] || bb_iccid_known[1]) && zijin_act_reemit_stage < 2u)
    return true;
  if (zijin_nas_owners[0].state == ZNAS_BINDING || zijin_nas_owners[1].state == ZNAS_BINDING)
    return true;
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) {
    if (zijin_nas_waitq[i].used) return true;
  }
  return false;
}

static void bb_nas_mux_report(unsigned second)
{
  uint32_t inflight = 0, waitq = 0;
  for (uint32_t i = 0; i < ZIJIN_NAS_RELAYS; ++i) inflight += zijin_nas_relays[i].used;
  for (uint32_t i = 0; i < ZIJIN_NAS_WAITQ; ++i) waitq += zijin_nas_waitq[i].used;
  const ZijinNasOwner &o0 = zijin_nas_owners[0], &o1 = zijin_nas_owners[1];
  printf("ZIJIN NAS mux: %u s: owners=%u/%u reg=0x%x/0x%x relayed=%u/%u ok=%u/%u timeout=%u/%u inds=%u/%u inflight=%u waitq=%u\n",
         second, unsigned(o0.state), unsigned(o1.state), o0.reg_mask, o1.reg_mask,
         o0.relayed, o1.relayed, o0.ok, o1.ok, o0.timed_out, o1.timed_out,
         o0.inds, o1.inds, inflight, waitq);
  if (second == 0u || bb_stats_verbose()) {
    for (uint8_t sub = 0; sub < 2u; ++sub) {
      const ZijinNasOwner &o = zijin_nas_owners[sub];
      printf("ZIJIN NAS sub%u: sys(%u) lte=%u/%u dom=%u cap=%u roam=%u forb=%u rej=%u/%u/%u nr=%u g=%u w=%u sim_rej=%u plmn=%u-%0*u | pref(%u) mode=0x%x dom=0x%x roam=0x%x net=%u usage=0x%x lte=0x%llx ext_lte=0x%llx band=0x%llx nr_band=0x%llx nr_dis=0x%x | rej_ind=%u last=%u/%u/%u@%u | ims=%u:0x%x/0x%llx\n",
             sub, unsigned(o.sys_valid), unsigned(o.lte_srv), unsigned(o.lte_true),
             unsigned(o.lte_dom), unsigned(o.lte_cap), unsigned(o.lte_roam), unsigned(o.lte_forb),
             unsigned(o.lte_rej_v), unsigned(o.lte_rej_dom), unsigned(o.lte_rej_cause),
             unsigned(o.nr_srv), unsigned(o.gsm_srv), unsigned(o.wcdma_srv), o.sim_rej,
             unsigned(o.sys_mcc), o.sys_pcs ? 3 : 2, unsigned(o.sys_mnc),
             unsigned(o.pref_valid), unsigned(o.pref_mode), o.pref_dom, unsigned(o.pref_roam),
             unsigned(o.pref_net_sel), o.pref_usage,
             static_cast<unsigned long long>(o.pref_lte_band),
             static_cast<unsigned long long>(o.pref_ext_lte_lo),
             static_cast<unsigned long long>(o.pref_band),
             static_cast<unsigned long long>(o.pref_nr_lo),
             o.pref_nr_dis,
             o.rej_count, unsigned(o.last_rej_rat), unsigned(o.last_rej_dom),
             unsigned(o.last_rej_cause), o.last_rej_ms,
             unsigned(bb_ims_pref[sub].valid), unsigned(bb_ims_pref[sub].radio_if),
             static_cast<unsigned long long>(bb_ims_pref[sub].mask));
    }
  }
}
