#!/usr/bin/env python3
"""Build the SM7325 modem stack: package/ZijinModem + UniXNU/drivers/QcomBaseband bridge."""
import argparse
import importlib.util
import json
import shutil
from pathlib import Path

STRICT_SOURCES = ("ZijinModemGlue.c", "FatVolume.c")
PORTED_SOURCES = ("mpss.c", "ipa.c", "nas.c", "cell.c", "loc.c")


def find_qcom_baseband(tree: Path) -> Path:
    candidates = [tree.parents[i] / "drivers/QcomBaseband/baseband" for i in (4, 3) if len(tree.parents) > i]
    candidates.append(Path(__file__).resolve().parents[2] / "UniXNU/drivers/QcomBaseband/baseband")
    for path in candidates:
        if (path / "coachz_baseband.cpp").is_file():
            return path
    raise SystemExit(f"QcomBaseband not found; tried: {candidates}")


def build_qcom_baseband(builder, tree: Path, output: Path):
    src_dir = find_qcom_baseband(tree)
    stage = output / "qcom-baseband"
    stage.mkdir(parents=True, exist_ok=True)
    for item in src_dir.iterdir():
        if item.is_file() and item.suffix in (".h", ".cpp"):
            shutil.copy2(item, stage / item.name)
    nas_mux_inc = tree / "kits/zijin/ZijinModem/ZijinNasMux.inc"
    if not nas_mux_inc.is_file():
        raise SystemExit(f"ZijinNasMux.inc not found at {nas_mux_inc}")
    shutil.copy2(nas_mux_inc, stage / "ZijinNasMux.inc")

    sahara = stage / "coachz_bb_sahara.h"
    sahara_text = sahara.read_text()
    old_chip = "#define CBS_CHIP_ID 0x009540e1u"
    if "#ifndef CBS_CHIP_ID" not in sahara_text:
        if old_chip not in sahara_text:
            raise SystemExit("CBS_CHIP_ID definition not found in coachz_bb_sahara.h")
        sahara_text = sahara_text.replace(
            old_chip,
            "#ifndef CBS_CHIP_ID\n" + old_chip + "\n#endif",
            1,
        )
    old_pk = "static const uint8_t cbs_default_pk_hash[32] = { 0xcc, 0x31, 0x53, 0xa8, 0x02, 0x93, 0x93, 0x9b, 0x90, 0xd0, 0x2d, 0x3b, 0xf8, 0xb2, 0x3e, 0x02, 0x92, 0xe4, 0x52, 0xfe, 0xf6, 0x62, 0xc7, 0x49, 0x98, 0x42, 0x1a, 0xda, 0xd4, 0x2a, 0x38, 0x0f };"
    new_pk = "static const uint8_t cbs_default_pk_hash[48] = { 0xd4, 0x0e, 0xee, 0x56, 0xf3, 0x19, 0x46, 0x65, 0x57, 0x41, 0x09, 0xa3, 0x92, 0x67, 0x72, 0x4a, 0xe7, 0x94, 0x41, 0x34, 0xcd, 0x53, 0xcb, 0x76, 0x7e, 0x29, 0x3d, 0x3c, 0x40, 0x49, 0x79, 0x55, 0xbc, 0x8a, 0x45, 0x19, 0xff, 0x99, 0x2b, 0x03, 0x1f, 0xad, 0xc6, 0x35, 0x50, 0x15, 0xac, 0x87 };"
    if old_pk not in sahara_text:
        raise SystemExit("cbs_default_pk_hash definition not found in coachz_bb_sahara.h")
    sahara_text = sahara_text.replace(old_pk, new_pk, 1)
    old_exec_len = "return command == CBS_EXEC_HW_ID ? 8u : command == CBS_EXEC_SERIAL ? 4u : 0u;"
    new_exec_len = "return command == CBS_EXEC_HW_ID ? 8u : command == CBS_EXEC_SERIAL ? 4u : command == 3u ? (uint32_t)sizeof cbs_default_pk_hash : 0u;"
    if old_exec_len not in sahara_text:
        raise SystemExit("cbs_execute_length body not found in coachz_bb_sahara.h")
    sahara_text = sahara_text.replace(old_exec_len, new_exec_len, 1)
    old_exec_data = "                if (argument == CBS_EXEC_HW_ID) cbs_put32(p + 4, CBS_CHIP_ID);\n                else cbs_put32(p, CBS_SERIAL);"
    new_exec_data = "                if (argument == CBS_EXEC_HW_ID) cbs_put32(p + 4, CBS_CHIP_ID);\n                else if (argument == 3u) __builtin_memcpy(p, cbs_default_pk_hash, sizeof cbs_default_pk_hash);\n                else cbs_put32(p, CBS_SERIAL);"
    if old_exec_data not in sahara_text:
        raise SystemExit("CBS_EXECUTE_DATA body not found in coachz_bb_sahara.h")
    sahara_text = sahara_text.replace(old_exec_data, new_exec_data, 1)
    sahara.write_text(sahara_text)

    qmux = stage / "coachz_bb_qmux.h"
    qmux_text = qmux.read_text()
    old_clients = "#define CBQ_MAX_CLIENTS 64u"
    new_clients = "#define CBQ_MAX_CLIENTS 192u"
    if old_clients not in qmux_text:
        raise SystemExit("CBQ_MAX_CLIENTS definition not found in coachz_bb_qmux.h")
    qmux_text = qmux_text.replace(old_clients, new_clients, 1)
    old_priv = "static inline int cbq_private_service(uint32_t service) { return service >= 0xe1u && service <= 0xeau; }"
    new_priv = "static inline int cbq_private_service(uint32_t service) { return (service >= 0xe1u && service <= 0xeau) || service == 0x2cu || service == 0x52u; }"
    if old_priv not in qmux_text:
        raise SystemExit("cbq_private_service definition not found in coachz_bb_qmux.h")
    qmux_text = qmux_text.replace(old_priv, new_priv, 1)
    old_free = "c->release_pending = !c->private_service;"
    new_free = "c->release_pending = !c->private_service && !(c->service == 0x03u && c->channel != CBQ_INTERNAL);"
    if old_free not in qmux_text:
        raise SystemExit("cbq_client_free release_pending line not found in coachz_bb_qmux.h")
    qmux.write_text(qmux_text.replace(old_free, new_free, 1))

    pdp = stage / "coachz_bb_pdp.cpp"
    pdp_text = pdp.read_text()

    def replace_pdp(text: str, old: str, new: str, label: str) -> str:
        if old not in text:
            raise SystemExit(f"{label} not found in coachz_bb_pdp.cpp")
        return text.replace(old, new, 1)

    pdp_text = replace_pdp(
        pdp_text,
        "static uint8_t bb_pdp_tx_data[kBbPdpTxBatch][CBP_MTU];",
        "static uint8_t bb_pdp_tx_data[kBbPdpTxBatch][CBP_MTU];\nstatic uint32_t bb_pdp_tx_pulse;",
        "bb_pdp_tx_pulse decl",
    )
    pdp_text = replace_pdp(
        pdp_text,
        "  if (sent_any) ++p->batches;",
        "  if (sent_any) {\n    ++p->batches;\n    if (bb_pdp_lock) {\n      IOLockLock(bb_pdp_lock);\n      bb_pdp_tx_pulse = 1;\n      IOLockUnlock(bb_pdp_lock);\n    }\n  }",
        "bb_pdp_tx_pulse mark on TX",
    )
    pdp_text = replace_pdp(
        pdp_text,
        "    case SIOCSIFFLAGS: case SIOCSIFADDR: case SIOCSIFDSTADDR: return 0;",
        "    case SIOCSIFFLAGS: case SIOCSIFADDR: case SIOCSIFDSTADDR: case SIOCDIFADDR: return 0;",
        "SIOCDIFADDR ioctl",
    )
    pdp_text = replace_pdp(
        pdp_text,
        """static void bb_pdp_report(unsigned second)
{
  if (!bb_pdp_lock) return;
  IOLockLock(bb_pdp_lock);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    const auto &p = bb_pdp_ifaces[i];
    uint32_t queued = 0;
    if (p.ifp) (void)ifnet_get_sndq_len(p.ifp, &queued);
    printf("COACHZ pdp: %u s unit %u families %u blocked %u queued %u tx %llu rx %llu drop %llu busy %llu staged %u batches %llu bytes_out %llu bytes_in %llu\\n",
      second, i, p.families, p.blocked, queued, p.tx, p.rx, p.dropped, p.busy,
      p.count, p.batches, p.bytes_out, p.bytes_in);
  }
  IOLockUnlock(bb_pdp_lock);
}""",
        """static int bb_pdp_activity(void)
{
  if (!bb_pdp_lock) return 0;
  int level = 0;
  IOLockLock(bb_pdp_lock);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    const auto &p = bb_pdp_ifaces[i];
    uint32_t queued = 0;
    if (p.ifp && p.families && !p.blocked) (void)ifnet_get_sndq_len(p.ifp, &queued);
    if (p.count || queued) {
      level = 2;
      break;
    }
    if (p.families && !p.blocked)
      level = 1;
  }
  IOLockUnlock(bb_pdp_lock);
  return level;
}
static bool bb_pdp_take_tx_pulse(void)
{
  if (!bb_pdp_lock) return false;
  IOLockLock(bb_pdp_lock);
  const bool pulsed = bb_pdp_tx_pulse != 0;
  bb_pdp_tx_pulse = 0;
  IOLockUnlock(bb_pdp_lock);
  return pulsed;
}
static void bb_pdp_report(unsigned second)
{
  if (!bb_pdp_lock) return;
  const bool verbose = second == 0u || bb_stats_verbose();
  uint32_t active_units = 0;
  IOLockLock(bb_pdp_lock);
  for (uint32_t i = 0; i < CBP_INTERFACES; i++) {
    const auto &p = bb_pdp_ifaces[i];
    uint32_t queued = 0;
    if (p.ifp) (void)ifnet_get_sndq_len(p.ifp, &queued);
    const bool idle = !p.families && !p.blocked && !queued && !p.tx && !p.rx && !p.dropped && !p.busy && !p.count;
    if (!verbose && idle) continue;
    active_units++;
    printf("COACHZ pdp: %u s unit %u families %u blocked %u queued %u tx %llu rx %llu drop %llu busy %llu staged %u batches %llu bytes_out %llu bytes_in %llu\\n",
      second, i, p.families, p.blocked, queued, p.tx, p.rx, p.dropped, p.busy,
      p.count, p.batches, p.bytes_out, p.bytes_in);
  }
  IOLockUnlock(bb_pdp_lock);
  if (!verbose && !active_units)
    printf("COACHZ pdp: %u s: all %u units idle\\n", second, CBP_INTERFACES);
}""",
        "bb_pdp_activity and bb_pdp_report",
    )
    pdp.write_text(pdp_text)

    source = stage / "coachz_baseband.cpp"
    bb_text = source.read_text()

    def replace_once(text: str, old: str, new: str, label: str) -> str:
        if old not in text:
            raise SystemExit(f"{label} not found in coachz_baseband.cpp")
        return text.replace(old, new, 1)

    bb_text = replace_once(
        bb_text,
        "#include <kern/clock.h>",
        """#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>""",
        "pexpert and errno includes",
    )

    bb_text = replace_once(
        bb_text,
        "#define BB_TX 64u                        // QMI messages waiting for the Wi-Fi thread",
        "#define BB_TX 256u                       // QMI messages waiting for the modem thread",
        "BB_TX size",
    )

    bb_text = replace_once(
        bb_text,
        "static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped;\nstatic void (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);\nstatic void (*bb_del_client)(uint32_t local_port);",
        """static uint32_t bb_tx_head, bb_tx_count, bb_tx_dropped, bb_tx_peak;
static uint32_t bb_tx_eagain_cnt;
static bb_tx bb_tx_retry;
static uint32_t bb_del_retry;
static int (*bb_send)(uint32_t local_port, uint32_t node, uint32_t port, const void *message, uint32_t length);
static int (*bb_del_client)(uint32_t local_port);
extern "C" void coachz_modem_data_kick(void);""",
        "bb_send/bb_del_client state",
    )

    bb_text = replace_once(
        bb_text,
        "void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t));",
        "void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), int (*del_client)(uint32_t));",
        "coachz_baseband_configure decl",
    )

    bb_text = replace_once(
        bb_text,
        "void coachz_baseband_poll(void);",
        "int coachz_baseband_poll(void);",
        "coachz_baseband_poll decl",
    )

    bb_text = replace_once(
        bb_text,
        "  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy };",
        """  bb_txq[(bb_tx_head + bb_tx_count++) % BB_TX] = { local_port, node, port, len, copy };
  if (bb_tx_count > bb_tx_peak) bb_tx_peak = bb_tx_count;""",
        "bb_tx_peak tracking",
    )

    bb_text = replace_once(
        bb_text,
        """  IOLockLock(bb_lock);
  bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  IOFreeData(copy, len);""",
        """  IOLockLock(bb_lock);
  bb_host_write(fChannel, copy, len);
  IOLockUnlock(bb_lock);
  if (fChannel == CBH_QMUX1 || fChannel == CBH_QMUX2) coachz_modem_data_kick();
  IOFreeData(copy, len);""",
        "write kick",
    )

    bb_text = replace_once(
        bb_text,
        "extern \"C\" void coachz_baseband_configure(void (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), void (*del_client)(uint32_t))",
        "extern \"C\" void coachz_baseband_configure(int (*send)(uint32_t, uint32_t, uint32_t, const void *, uint32_t), int (*del_client)(uint32_t))",
        "coachz_baseband_configure def",
    )

    bb_text = replace_once(
        bb_text,
        """extern "C" void coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return;
  bb_tx batch[16];
  uint32_t n = 0, released[16], r = 0, port;
  IOLockLock(bb_lock);
  bb_esim_step();
  while (bb_tx_count && n < 16) {
    batch[n++] = bb_txq[bb_tx_head];
    bb_tx_head = (bb_tx_head + 1) % BB_TX;
    bb_tx_count--;
  }
  while (r < 16 && (port = cbq_next_release(&bb_qmux))) released[r++] = port;
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < n; i++) {
    bb_send(batch[i].local_port, batch[i].node, batch[i].port, batch[i].data, batch[i].len);
    IOFreeData(batch[i].data, batch[i].len);
  }
  for (uint32_t i = 0; i < r; i++)
    if (bb_del_client) bb_del_client(released[i]);
  bb_pdp_poll();
}""",
        """extern "C" int coachz_baseband_poll(void)
{
  if (!bb_lock || !bb_send) return 0;
  for (uint32_t i = 0; i < 32; i++) {
    uint32_t port = bb_del_retry;
    if (!port) {
      IOLockLock(bb_lock);
      port = cbq_next_release(&bb_qmux);
      IOLockUnlock(bb_lock);
    }
    if (!port) break;
    bb_del_retry = 0;
    if (bb_del_client) {
      const int rc = bb_del_client(port);
      if (rc == EAGAIN) {
        bb_del_retry = port;
        bb_tx_eagain_cnt++;
        break;
      }
    }
  }
  IOLockLock(bb_lock);
  bb_esim_step();
  bb_nas_mux_poll();
  IOLockUnlock(bb_lock);
  for (uint32_t i = 0; i < 64; i++) {
    bb_tx cur = { 0, 0, 0, 0, nullptr };
    if (bb_tx_retry.data) {
      cur = bb_tx_retry;
      bb_tx_retry.data = nullptr;
    } else {
      IOLockLock(bb_lock);
      if (bb_tx_count) {
        cur = bb_txq[bb_tx_head];
        bb_tx_head = (bb_tx_head + 1) % BB_TX;
        bb_tx_count--;
      }
      IOLockUnlock(bb_lock);
    }
    if (!cur.data) break;
    const int rc = bb_send(cur.local_port, cur.node, cur.port, cur.data, cur.len);
    if (rc == EAGAIN) {
      bb_tx_retry = cur;
      bb_tx_eagain_cnt++;
      break;
    }
    IOFreeData(cur.data, cur.len);
    if (rc) {
      IOLockLock(bb_lock);
      bb_tx_dropped++;
      IOLockUnlock(bb_lock);
    }
  }
  bb_pdp_poll();
  IOLockLock(bb_lock);
  const bool more = bb_tx_retry.data != nullptr || bb_del_retry != 0 || bb_tx_count != 0;
  IOLockUnlock(bb_lock);
  return more ? 1 : 0;
}""",
        "coachz_baseband_poll def",
    )

    bb_text = replace_once(
        bb_text,
        "static struct XiguaNasImsPrefState bb_ims_pref;",
        "static struct XiguaNasImsPrefState bb_ims_pref[2];",
        "bb_ims_pref per-sub array",
    )

    bb_text = replace_once(
        bb_text,
        "extern \"C\" int coachz_baseband_enabled(void)\n{\n  static int cached = -1;\n  if (cached < 0) {\n    OSData *value = bb_chosen(\"/chosen\", \"coachz-baseband\");\n    uint32_t on = 0;\n    if (value && value->getLength() == 4) memcpy(&on, value->getBytesNoCopy(), 4);\n    OSSafeReleaseNULL(value);\n    cached = on != 0;\n  }\n  return cached;\n}",
        """extern "C" int coachz_baseband_enabled(void)
{
  static int cached = -1;
  if (cached < 0) {
    OSData *value = bb_chosen("/chosen", "coachz-baseband");
    uint32_t on = 0;
    if (value && value->getLength() == 4) memcpy(&on, value->getBytesNoCopy(), 4);
    OSSafeReleaseNULL(value);
    cached = on != 0;
  }
  return cached;
}

static int bb_boot_flag(const char *name, int *cached)
{
  if (*cached < 0) {
    uint32_t val = 0;
    *cached = (PE_parse_boot_argn(name, &val, sizeof val) && val != 0) ? 1 : 0;
  }
  return *cached;
}

static int bb_esim_enabled(void)
{
  static int cached = -1;
  return bb_boot_flag("modem_esim", &cached);
}

static int bb_ims_enabled(void)
{
  static int cached = -1;
  if (cached < 0) {
    uint32_t val = 1;
    cached = (!PE_parse_boot_argn("modem_ims", &val, sizeof val) || val != 0) ? 1 : 0;
  }
  return cached;
}

static int bb_qmi_trace_enabled(void)
{
  static int cached = -1;
  return bb_boot_flag("modem_qmi_trace", &cached);
}

static int bb_stats_verbose(void)
{
  static int cached = -1;
  return bb_boot_flag("modem_stats", &cached);
}""",
        "modem boot flag helpers",
    )

    bb_text = replace_once(
        bb_text,
        """  bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
  cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
           bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
  // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
  const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
  uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
  cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);""",
        """  if (bb_esim_enabled()) {
    bb_esim_in = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
    bb_esim_resp = static_cast<uint8_t *>(IOMallocData(BB_ESIM_BYTES));
    cbe_init(&bb_esim, bb_esim_in, bb_esim_in ? BB_ESIM_BYTES : 0,
             bb_esim_resp, bb_esim_resp ? BB_ESIM_BYTES : 0);
    // Read-only eUICC answers (coachz_bb_esim.h): preserve 16 KiB per entry.
    const uint32_t cache_bytes = CBE_CACHE_ENTRIES * 16384u;
    uint8_t *cache = static_cast<uint8_t *>(IOMallocData(cache_bytes));
    cbe_set_cache(&bb_esim, cache, cache ? cache_bytes : 0);
  } else {
    cbe_init(&bb_esim, nullptr, 0, nullptr, 0);
    bb_esim.slots.known = 1;
    bb_esim.slots.euicc = 0;
    bb_esim.caps[0] = CBE_CAP_NONE;
    bb_esim.caps[1] = CBE_CAP_NONE;
  }""",
        "bb_init eSIM gating",
    )

    bb_text = replace_once(
        bb_text,
        "static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)\n{\n  if (!service || n < 7u) return;",
        "static void bb_trace(const char *dir, uint32_t channel, uint32_t service, uint32_t cid, const uint8_t *sdu, uint32_t n)\n{\n  if (!bb_qmi_trace_enabled() || !service || n < 7u) return;",
        "bb_trace boot flag gating",
    )

    bb_text = replace_once(
        bb_text,
        """static void bb_nas_emit_ims_pref_ind(void)
{
  if (!bb_ims_pref.valid) return;
  uint8_t ind[32];
  const uint32_t ind_len = xigua_nas_ims_pref_build_ind(bb_ims_pref.radio_if, bb_ims_pref.mask, ind, sizeof ind);
  if (!ind_len || ind_len + CBQ_HDR > sizeof bb_out) return;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; ++i) {
    if (!bb_ims_pref_sub_on[i]) continue;
    const auto &cl = bb_qmux.client[i];
    if (!cl.used || cl.service != CBD_SVC_NAS || cl.channel != bb_ims_pref_sub_ch[i] || cl.cid != bb_ims_pref_sub_cid[i]) {
      bb_ims_pref_sub_on[i] = 0;
      continue;
    }
    const uint32_t hdr = cbq_frame_header(bb_out, ind_len, CBD_SVC_NAS, cl.cid);
    memcpy(bb_out + hdr, ind, ind_len);
    bb_push(cl.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, hdr + ind_len);
  }
}""",
        """static uint8_t bb_nas_mux_client_sub(uint32_t slot);

static void bb_nas_emit_ims_pref_ind(uint8_t sub)
{
  if (!bb_ims_enabled() || sub >= 2u || !bb_ims_pref[sub].valid) return;
  uint8_t ind[32];
  const uint32_t ind_len = xigua_nas_ims_pref_build_ind(bb_ims_pref[sub].radio_if, bb_ims_pref[sub].mask, ind, sizeof ind);
  if (!ind_len || ind_len + CBQ_HDR > sizeof bb_out) return;
  uint32_t sent = 0u;
  for (uint32_t i = 0; i < CBQ_MAX_CLIENTS; ++i) {
    if (!bb_ims_pref_sub_on[i]) continue;
    const auto &cl = bb_qmux.client[i];
    if (!cl.used || cl.service != CBD_SVC_NAS || cl.channel != bb_ims_pref_sub_ch[i] || cl.cid != bb_ims_pref_sub_cid[i]) {
      bb_ims_pref_sub_on[i] = 0;
      continue;
    }
    if (bb_nas_mux_client_sub(i) != sub) continue;
    const uint32_t hdr = cbq_frame_header(bb_out, ind_len, CBD_SVC_NAS, cl.cid);
    memcpy(bb_out + hdr, ind, ind_len);
    bb_push(cl.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, hdr + ind_len);
    sent++;
  }
  printf("ZIJIN IMS emit: sub=%u sent=%u rat=0x%x mask=0x%llx\\n",
         sub, sent, unsigned(bb_ims_pref[sub].radio_if),
         static_cast<unsigned long long>(bb_ims_pref[sub].mask));
}""",
        "bb_nas_emit_ims_pref_ind per-sub gating",
    )

    bb_text = replace_once(
        bb_text,
        """static int bb_nas_ims_host_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_NAS || !cbd_sdu_ok(sdu, r.len) || sdu[0] != 0u) return 0;""",
        """static uint32_t bb_ims_req_logs;

static int bb_nas_ims_host_request(const struct cbq_result &r, const uint8_t *sdu)
{
  if (r.service != CBD_SVC_NAS || !cbd_sdu_ok(sdu, r.len) || sdu[0] != 0u) return 0;""",
        "bb_ims_req_logs decl",
    )

    bb_text = replace_once(
        bb_text,
        """  if (msg == XIGUA_NAS_GET_IMS_PREF) {
    uint8_t tlvs[16];
    const uint32_t tlen = bb_ims_pref.valid ?
      xigua_nas_ims_pref_encode_tlv(XIGUA_NAS_IMS_PREF_RESP_TLV, bb_ims_pref.radio_if, bb_ims_pref.mask, tlvs, sizeof tlvs) : 0u;""",
        """  if (msg == XIGUA_NAS_GET_IMS_PREF) {
    uint8_t tlvs[16];
    const uint8_t sub = bb_nas_mux_client_sub(r.local_port - CBQ_PORT_BASE);
    if (bb_ims_req_logs < 48u) {
      bb_ims_req_logs++;
      printf("ZIJIN IMS req73: sub=%u cid=%u en=%d valid=%u rat=0x%x mask=0x%llx\\n",
             sub, r.cid, bb_ims_enabled(), unsigned(bb_ims_pref[sub].valid),
             unsigned(bb_ims_pref[sub].radio_if),
             static_cast<unsigned long long>(bb_ims_pref[sub].mask));
    }
    const uint32_t tlen = (bb_ims_enabled() && bb_ims_pref[sub].valid) ?
      xigua_nas_ims_pref_encode_tlv(XIGUA_NAS_IMS_PREF_RESP_TLV, bb_ims_pref[sub].radio_if, bb_ims_pref[sub].mask, tlvs, sizeof tlvs) : 0u;""",
        "XIGUA_NAS_GET_IMS_PREF per-sub gating",
    )

    bb_text = replace_once(
        bb_text,
        """  if (msg == XIGUA_NAS_UPDATE_VONR) {
    uint32_t state = 0;""",
        """  if (msg == XIGUA_NAS_UPDATE_VONR) {
    if (bb_ims_req_logs < 48u) {
      bb_ims_req_logs++;
      printf("ZIJIN IMS req: sub=%u cid=%u msg=0x%x\\n", bb_nas_mux_client_sub(r.local_port - CBQ_PORT_BASE), r.cid, msg);
    }
    uint32_t state = 0;""",
        "XIGUA_NAS_UPDATE_VONR diag log",
    )

    bb_text = replace_once(
        bb_text,
        """  if (msg == XIGUA_NAS_START_IMS_REG_UAC || msg == XIGUA_NAS_STOP_IMS_REG_UAC) {
    uint8_t tlvs[12];""",
        """  if (msg == XIGUA_NAS_START_IMS_REG_UAC || msg == XIGUA_NAS_STOP_IMS_REG_UAC) {
    if (bb_ims_req_logs < 48u) {
      bb_ims_req_logs++;
      printf("ZIJIN IMS req: sub=%u cid=%u msg=0x%x\\n", bb_nas_mux_client_sub(r.local_port - CBQ_PORT_BASE), r.cid, msg);
    }
    uint8_t tlvs[12];""",
        "XIGUA_NAS_IMS_REG_UAC diag log",
    )

    bb_text = replace_once(
        bb_text,
        """  if (msg == XIGUA_NAS_IMS_CALL_STATE) {
    uint32_t status = 0;""",
        """  if (msg == XIGUA_NAS_IMS_CALL_STATE) {
    if (bb_ims_req_logs < 48u) {
      bb_ims_req_logs++;
      printf("ZIJIN IMS req: sub=%u cid=%u msg=0x%x\\n", bb_nas_mux_client_sub(r.local_port - CBQ_PORT_BASE), r.cid, msg);
    }
    uint32_t status = 0;""",
        "XIGUA_NAS_IMS_CALL_STATE diag log",
    )

    bb_text = replace_once(
        bb_text,
        "      const uint8_t mode = bb_ims_pref.valid && bb_ims_pref.radio_if ? bb_ims_pref.radio_if : XIGUA_NAS_RAT_LTE;",
        "      const uint8_t sub = bb_nas_mux_client_sub(r.local_port - CBQ_PORT_BASE);\n      const uint8_t mode = bb_ims_pref[sub].valid && bb_ims_pref[sub].radio_if ? bb_ims_pref[sub].radio_if : XIGUA_NAS_RAT_LTE;",
        "XIGUA_NAS_IMS_CALL_STATE per-sub mode",
    )

    bb_text = replace_once(
        bb_text,
        "static void bb_esim_step(void)\n{\n  if (!bb_esim_in || !bb_esim_resp) return;",
        "static void bb_esim_step(void)\n{\n  if (!bb_esim_enabled() || !bb_esim_in || !bb_esim_resp) return;",
        "bb_esim_step gating",
    )

    bb_text = replace_once(
        bb_text,
        """  IOLockLock(bb_lock);
  const bool more = bb_tx_retry.data != nullptr || bb_del_retry != 0 || bb_tx_count != 0;
  IOLockUnlock(bb_lock);
  return more ? 1 : 0;""",
        """  const bool tx_pulsed = bb_pdp_take_tx_pulse();
  const int pdp_act = bb_pdp_activity();
  IOLockLock(bb_lock);
  const bool busy = bb_tx_retry.data != nullptr || bb_del_retry != 0 || bb_tx_count != 0 || bb_nas_mux_busy() || pdp_act == 2;
  IOLockUnlock(bb_lock);
  int flags = busy ? 1 : 0;
  if (pdp_act >= 1) flags |= 2;
  if (tx_pulsed) flags |= 4;
  return flags;""",
        "coachz_baseband_poll activity flags",
    )

    bb_text = replace_once(
        bb_text,
        """  printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget\\n", second, bb_trace_lines, bb_trace_held);""",
        """  const bool verbose = second == 0u || bb_qmi_trace_enabled() || bb_stats_verbose();
  if (verbose) {
    printf("COACHZ qmi: %u s: %u trace lines, %u held back by the budget; tx peak %u queued %u retry %u del_retry %u eagain %u\\n",
           second, bb_trace_lines, bb_trace_held, bb_tx_peak, bb_tx_count, bb_tx_retry.data ? 1u : 0u, bb_del_retry ? 1u : 0u, bb_tx_eagain_cnt);
  } else {
    printf("COACHZ tx: %u s: peak %u queued %u retry %u del_retry %u eagain %u trace %u/%u\\n",
           second, bb_tx_peak, bb_tx_count, bb_tx_retry.data ? 1u : 0u, bb_del_retry ? 1u : 0u, bb_tx_eagain_cnt, bb_trace_lines, bb_trace_held);
  }
  bb_nas_mux_report(second);""",
        "coachz_baseband_report tx stats",
    )

    bb_text = replace_once(
        bb_text,
        """  for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
    const bb_channel *ch = &bb_ch[c];
    if (ch->opens)
      printf("COACHZ baseband: %s: opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\\n",
             cbh_published[c], ch->opens, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
             ch->reads_waiting);
  }""",
        """  if (verbose) {
    for (uint32_t c = 0; c < CBH_PUBLISHED; c++) {
      const bb_channel *ch = &bb_ch[c];
      if (ch->opens)
        printf("COACHZ baseband: %s: opens %u, in %u frames %u bytes, out %u frames %u bytes, dropped %u, queued %u, reads waiting %u\\n",
               cbh_published[c], ch->opens, ch->frames_in, ch->bytes_in, ch->frames_out, ch->bytes_out, ch->frames_dropped, ch->count,
               ch->reads_waiting);
    }
  } else {
    char line[384];
    int pos = snprintf(line, sizeof line, "COACHZ ch: %u s:", second);
    for (uint32_t c = 0; c < CBH_PUBLISHED && pos >= 0 && (size_t)pos < sizeof line; c++) {
      const bb_channel *ch = &bb_ch[c];
      if (!ch->opens) continue;
      pos += snprintf(line + pos, sizeof line - (size_t)pos, " %s=%u/%u(q%u d%u w%u)",
                      cbh_published[c], ch->frames_in, ch->frames_out, ch->count, ch->frames_dropped, ch->reads_waiting);
    }
    printf("%s\\n", line);
  }""",
        "coachz_baseband_report compact channels",
    )

    bb_text = replace_once(
        bb_text,
        """      if (xigua_nas_ims_pref_observe_sysinfo(&bb_ims_pref, sdu, size))
        bb_nas_emit_ims_pref_ind();""",
        """      if (bb_ims_enabled() && xigua_nas_ims_pref_observe_sysinfo(&bb_ims_pref[0], sdu, size))
        bb_nas_emit_ims_pref_ind(0);""",
        "coachz_baseband_qrtr IMS pref fallback",
    )

    bb_text = replace_once(
        bb_text,
        """static void bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
  if (!cbd_board_request_allowed(r.service, sdu, r.len)) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0u, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  if (bb_nas_ims_host_request(r, sdu)) return;""",
        """static int bb_nas_mux_host_request(const struct cbq_result &r, const uint8_t *sdu);

static void bb_to_modem(const struct cbq_result &r, const uint8_t *sdu)
{
  if (!cbd_board_request_allowed(r.service, sdu, r.len)) {
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0u, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(r.channel ? CBH_QMUX2 : CBH_QMUX1, bb_out, n);
    return;
  }
  if (bb_nas_ims_host_request(r, sdu)) return;
  if (bb_nas_mux_host_request(r, sdu)) return;
  if (r.service == 0x2au && cbd_sdu_ok(sdu, r.len) && sdu[0] == 0u && cbd_rd16(sdu + 3) == 0x004eu) {
    uint32_t slen = 0u, tlen = 0u;
    const uint8_t *sv = cbd_find(sdu, r.len, 0x01u, &slen);
    const uint8_t *tv = cbd_find(sdu, r.len, 0x10u, &tlen);
    const uint32_t target_sub = (sv && slen == 4u) ? cbd_rd32(sv) : 0xffffffffu;
    const uint32_t switch_type = (tv && tlen == 4u) ? cbd_rd32(tv) : 0xffu;
    if (r.len <= 120u) {
      uint8_t dds_req[128];
      uint32_t dds_len = r.len;
      memcpy(dds_req, sdu, r.len);
      bool forced = false;
      if (tv && tlen == 4u && tv >= sdu && static_cast<size_t>(tv - sdu) + 4u <= r.len) {
        if (switch_type == 0u) {
          const size_t off = static_cast<size_t>(tv - sdu);
          dds_req[off] = 1u;
          dds_req[off + 1u] = 0u;
          dds_req[off + 2u] = 0u;
          dds_req[off + 3u] = 0u;
          forced = true;
        }
      } else if (!tv) {
        static const uint8_t kTempTlv[7] = { 0x10u, 4u, 0u, 1u, 0u, 0u, 0u };
        memcpy(dds_req + dds_len, kTempTlv, sizeof kTempTlv);
        dds_len += sizeof kTempTlv;
        cbq_wr16(dds_req + 5, dds_len - 7u);
        forced = true;
      }
      if (forced)
        printf("ZIJIN DSD: switch-dds req cid=%u sub=%u type=%u->1(temp)\\n", r.cid, target_sub, switch_type);
      else
        printf("ZIJIN DSD: switch-dds req cid=%u sub=%u type=%u\\n", r.cid, target_sub, switch_type);
      bb_queue_tx(r.local_port, r.node, r.port, dds_req, dds_len);
      return;
    }
    printf("ZIJIN DSD: switch-dds req cid=%u sub=%u type=%u\\n", r.cid, target_sub, switch_type);
  }
  if (r.service == 0x09u && cbd_sdu_ok(sdu, r.len) && sdu[0] == 0u) {
    static uint32_t zijin_voice_req_logs;
    if (zijin_voice_req_logs < 32u) {
      zijin_voice_req_logs++;
      printf("ZIJIN VOICE req: cid=%u msg=0x%x\\n", r.cid, unsigned(cbd_rd16(sdu + 3)));
    }
  }""",
        "ZijinNasMux include and bb_to_modem hook",
    )

    bb_text = replace_once(
        bb_text,
        """// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)""",
        """#include "ZijinNasMux.inc"

// A private request the bridge answers itself: 1 when it did.
static int bb_private_answer(uint32_t channel, const struct cbq_result &r, const uint8_t *sdu)""",
        "ZijinNasMux include placement after bb_activation_indicate",
    )

    bb_text = replace_once(
        bb_text,
        """  case CBQ_TO_HOST:
    bb_push(channel, bb_out, r.len);""",
        """  case CBQ_TO_HOST:
    bb_push(channel, bb_out, r.len);
    if (data[4] == 0u) bb_nas_mux_on_ctl(qmux, data + CBQ_HDR, r);""",
        "ZijinNasMux CTL hook",
    )

    bb_text = replace_once(
        bb_text,
        "  cbq_server_new(&bb_qmux, service, version_instance, node, port);",
        "  cbq_server_new(&bb_qmux, service, version_instance, node, port);\n  bb_nas_mux_on_new_server(service);",
        "ZijinNasMux new_server hook",
    )

    bb_text = replace_once(
        bb_text,
        "  if (service == CBD_SVC_WDS) bzero(bb_pdp_clients, sizeof bb_pdp_clients);",
        "  if (service == CBD_SVC_WDS) bzero(bb_pdp_clients, sizeof bb_pdp_clients);\n  bb_nas_mux_on_del_server(service);",
        "ZijinNasMux del_server hook",
    )

    bb_text = replace_once(
        bb_text,
        """    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
    if (bb_esim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_esim_slot) {""",
        """    bb_trace("int-rx", 0, r.service, r.cid, static_cast<const uint8_t *>(body), size);
    if (bb_nas_mux_qrtr(dst_port, static_cast<const uint8_t *>(body), size)) {
      IOLockUnlock(bb_lock);
      return 1;
    }
    if (bb_esim_slot >= 0 && dst_port == CBQ_PORT_BASE + (uint32_t)bb_esim_slot) {""",
        "ZijinNasMux qrtr hook",
    )

    bb_text = replace_once(
        bb_text,
        """    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);""",
        """    if (r.service == CBD_SVC_WDS) bb_pdp_note(dst_port, r.cid, r.channel, static_cast<const uint8_t *>(body), size);
    {
      const uint8_t *dsdu = static_cast<const uint8_t *>(body);
      if (r.service == 0x2au && cbd_sdu_ok(dsdu, size) && cbd_rd16(dsdu + 3) == 0x004eu &&
          (dsdu[0] == CBQ_QMI_RESPONSE || dsdu[0] == CBQ_QMI_INDICATION)) {
        uint32_t t10_len = 0u;
        const uint8_t *t10 = cbd_find(dsdu, size, 0x10u, &t10_len);
        const uint32_t err = dsdu[0] == CBQ_QMI_RESPONSE ? cbd_error(dsdu, size) : 0u;
        if (t10 && t10_len == 4u)
          printf("ZIJIN DSD: switch-dds type=%u cid=%u err=0x%x t10=%u\\n", dsdu[0], r.cid, err, cbd_rd32(t10));
        else
          printf("ZIJIN DSD: switch-dds type=%u cid=%u err=0x%x\\n", dsdu[0], r.cid, err);
      } else if (r.service == CBD_SVC_WDS && cbd_sdu_ok(dsdu, size) &&
                 dsdu[0] == CBQ_QMI_INDICATION && cbd_rd16(dsdu + 3) == 0x00c6u) {
        uint32_t alen = 0u;
        const uint8_t *act = cbd_find(dsdu, size, 0x01u, &alen);
        printf("ZIJIN WDS: attach-params ind cid=%u action=%u\\n", r.cid, (act && alen >= 1u) ? unsigned(act[0]) : 0xffu);
      }
    }""",
        "DSD 0x4e and WDS 0xc6 diagnostic hooks",
    )

    bb_text = replace_once(
        bb_text,
        """  if (r.service == CBE_SVC_VINYL) {
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push(channel, bb_out, n);
    return 1;
  }""",
        """  if (r.service == CBE_SVC_VINYL) {
    if (!bb_esim_enabled()) {
      const uint32_t err = message == CBE_VINYL_COMMAND ? CBE_ERR_VINYL_NOCAPABLE_UICC : CBQ_ERR_NOT_SUPPORTED;
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, err, nullptr, 0, bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      return 1;
    }
    const uint32_t n = bb_esim_in && bb_esim_resp ?
      cbe_host(&bb_esim, r.channel, r.cid, sdu, r.len, bb_out, sizeof bb_out, bb_now_ms()) :
      cbq_private_answer(sdu, r.service, r.cid, CBE_ERR_NO_MEMORY, nullptr, 0, bb_out, sizeof bb_out);
    if (!n) return 0;
    if (n != CBE_DEFERRED) bb_push(channel, bb_out, n);
    return 1;
  }
  if (r.service == 0x2cu) {
    const bool mfse_sync = message == 0x0020u;
    if (mfse_sync || message == 0x0800u) {
      static const uint8_t kNoSync[7] = { 0x11, 4, 0, 0x1f, 0, 0, 0 };
      const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, mfse_sync ? 0x1fu : 0u,
                                            mfse_sync ? kNoSync : nullptr, mfse_sync ? 7u : 0u,
                                            bb_out, sizeof bb_out);
      if (n) bb_push(channel, bb_out, n);
      printf("COACHZ baseband: MFSE 0x%x answered (%s)\\n", message, mfse_sync ? "no-sync 0x1f" : "ok");
      return 1;
    }
  }
  if (r.service == 0x52u || r.service == 0xe1u) {
    static uint32_t zijin_audio_logs;
    if (zijin_audio_logs < 128u) {
      zijin_audio_logs++;
      char tags[128];
      tags[0] = '\\0';
      uint32_t pos = 0u;
      if (cbd_sdu_ok(sdu, r.len)) {
        const uint32_t end = 7u + cbd_rd16(sdu + 5);
        for (uint32_t at = 7u; at + 3u <= end && pos + 8u < sizeof tags;) {
          const uint32_t t = sdu[at];
          const uint32_t z = cbd_rd16(sdu + at + 1);
          at += 3u;
          if (z > end - at) break;
          const int w = snprintf(tags + pos, sizeof tags - pos, "%s%02x:%u", pos ? "," : "", t, z);
          if (w <= 0 || static_cast<uint32_t>(w) >= sizeof tags - pos) break;
          pos += static_cast<uint32_t>(w);
          at += z;
        }
      }
      printf("ZIJIN AUDIO: svc=0x%x cid=%u msg=0x%x len=%u tags=%s -> ok\\n",
             r.service, r.cid, message, r.len, tags);
    }
    const uint32_t n = cbq_private_answer(sdu, r.service, r.cid, 0u, nullptr, 0, bb_out, sizeof bb_out);
    if (n) bb_push(channel, bb_out, n);
    if (r.service == 0x52u && message == 0x003fu) {
      static const uint8_t kMsInitOk[7] = { 0x01u, 4u, 0u, 0u, 0u, 0u, 0u };
      const uint32_t m = cbq_private_indication(0x003fu, r.service, r.cid, kMsInitOk, sizeof kMsInitOk, bb_out, sizeof bb_out);
      if (m) bb_push(channel, bb_out, m);
      printf("ZIJIN AUDIO: svc=0x52 cid=%u sent 0x3f init-ind ok\\n", r.cid);
    }
    return 1;
  }""",
        "MFSE 0x2c RFS sync answer",
    )

    bb_text = replace_once(
        bb_text,
        "static thread_call_t bb_complete_call;",
        """static thread_call_t bb_complete_call;
static thread_call_t bb_sahara_start_call;
struct bb_sahara_start_completion {
  OSAsyncReference64 reference;
  uint64_t ready_at;
  uint32_t generation;
  uint32_t direction;
  IOReturn status;
};
static bb_sahara_start_completion bb_sahara_starts[8];
static unsigned bb_sahara_start_count;
static void bb_complete_sahara_start(thread_call_param_t, thread_call_param_t);""",
        "bb_complete_call declaration",
    )

    bb_text = replace_once(
        bb_text,
        "  bb_complete_call = thread_call_allocate(bb_complete, nullptr);",
        """  bb_complete_call = thread_call_allocate(bb_complete, nullptr);
  bb_sahara_start_call = thread_call_allocate(bb_complete_sahara_start, nullptr);""",
        "bb_complete_call allocation",
    )

    bb_text = replace_once(
        bb_text,
        """class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
};""",
        """class CoachzBasebandAsync : public IOUserClient {
public:
  static IOReturn send(OSAsyncReference64 reference, IOReturn result, io_user_reference_t *args, UInt32 count)
  {
    return sendAsyncResult64(reference, result, args, count);
  }
  static IOReturn releaseRef(OSAsyncReference64 reference)
  {
    return releaseAsyncReference64(reference);
  }
};

// The stock channel start owns an async completion. Finish after leaving the user-client method.
static void bb_complete_sahara_start(thread_call_param_t, thread_call_param_t)
{
  for (;;) {
    IOLockLock(bb_lock);
    if (!bb_sahara_start_count) {
      IOLockUnlock(bb_lock);
      return;
    }
    const uint64_t deadline = bb_sahara_starts[0].ready_at;
    uint64_t now;
    clock_get_uptime(&now);
    if (now < deadline) {
      thread_call_enter_delayed(bb_sahara_start_call, deadline);
      IOLockUnlock(bb_lock);
      return;
    }
    bb_sahara_start_completion completion = bb_sahara_starts[0];
    memmove(bb_sahara_starts, bb_sahara_starts + 1, --bb_sahara_start_count * sizeof completion);
    const bb_channel &channel = bb_ch[CBH_SAHARA];
    if (!channel.owner || channel.opens != completion.generation) completion.status = kIOReturnAborted;
    IOLockUnlock(bb_lock);

    (void)CoachzBasebandAsync::send(completion.reference, completion.status, nullptr, 0);
    CoachzBasebandAsync::releaseRef(completion.reference);
  }
}

static IOReturn bb_queue_sahara_start(IOExternalMethodArguments *args, void *owner)
{
  if (args->scalarInputCount != 1 || args->scalarInput[0] > 1) return kIOReturnBadArgument;
  if (!bb_sahara_start_call) return kIOReturnNoResources;
  IOLockLock(bb_lock);
  const bb_channel &channel = bb_ch[CBH_SAHARA];
  if (channel.owner != owner || bb_sahara_start_count == sizeof bb_sahara_starts / sizeof *bb_sahara_starts) {
    IOLockUnlock(bb_lock);
    return kIOReturnNoResources;
  }
  bb_sahara_start_completion &completion = bb_sahara_starts[bb_sahara_start_count++];
  memset(&completion, 0, sizeof completion);
  memcpy(completion.reference, args->asyncReference, sizeof(io_user_reference_t) *
         (args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count));
  completion.generation = channel.opens;
  completion.direction = (uint32_t)args->scalarInput[0];
  completion.status = kIOReturnSuccess;
  clock_interval_to_deadline(1, kMillisecondScale, &completion.ready_at);
  thread_call_enter_delayed(bb_sahara_start_call, bb_sahara_starts[0].ready_at);
  IOLockUnlock(bb_lock);
  return kIOReturnSuccess;
}

static void bb_cancel_sahara_start(IOExternalMethodArguments *args, void *owner)
{
  if (args->scalarInputCount != 1 || args->scalarInput[0] > 1) return;
  IOLockLock(bb_lock);
  const bb_channel &channel = bb_ch[CBH_SAHARA];
  if (channel.owner == owner) {
    for (unsigned i = 0; i < bb_sahara_start_count; ++i) {
      bb_sahara_start_completion &entry = bb_sahara_starts[i];
      if (entry.generation == channel.opens && entry.direction == args->scalarInput[0])
        entry.status = kIOReturnAborted;
    }
  }
  IOLockUnlock(bb_lock);
}""",
        "CoachzBasebandAsync class",
    )

    bb_text = replace_once(
        bb_text,
        """IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    return free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
  }
  case 1:     // close
    closeChannel();
    return kIOReturnSuccess;
  case 2:
    return write(args);
  case 3:
    return read(args);
  case 4:     // sendImage (BHI): the modem is already running; the image is accepted and dropped
    printf("COACHZ baseband: %s sendImage %llu bytes dropped\\n", cbh_published[fChannel], args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
    return kIOReturnSuccess;
  case 5:
    return readRegister(args);
  case 6:     // abort channel: pending reads end
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 7:     // start channel
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    return kIOReturnSuccess;
  case 11:    // register time event: none is ever sent
    return kIOReturnSuccess;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\\n", cbh_published[fChannel], selector);
    return kIOReturnUnsupported;
  }
}""",
        """IOReturn AppleBasebandPCIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                                    OSObject *, void *)
{
  if (!args) return kIOReturnBadArgument;
  IOReturn ret = kIOReturnSuccess;
  switch (selector) {
  case 0: {   // open
    IOLockLock(bb_lock);
    bb_channel *ch = &bb_ch[fChannel];
    const bool free_channel = !ch->owner || ch->owner == this;
    if (free_channel) {
      ch->owner = this;
      if (!ch->opens++) printf("COACHZ baseband: %s opened\\n", cbh_published[fChannel]);
      if (fChannel == CBH_SAHARA && bb_boot_image_sent) {
        bb_boot_image_sent = false;
        bb_sahara_restart();
      }
    }
    IOLockUnlock(bb_lock);
    ret = free_channel ? kIOReturnSuccess : kIOReturnExclusiveAccess;
    break;
  }
  case 1:     // close
    closeChannel();
    break;
  case 2:
    ret = write(args);
    break;
  case 3:
    ret = read(args);
    break;
  case 4:     // sendImage (BHI): the modem is already running; the image is accepted and dropped
    printf("COACHZ baseband: %s sendImage %llu bytes dropped\\n", cbh_published[fChannel], args->scalarInputCount > 1 ? args->scalarInput[1] : 0ull);
    IOLockLock(bb_lock);
    if (fChannel == CBH_PBL) bb_boot_image_sent = true;
    IOLockUnlock(bb_lock);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 2, args->scalarInputCount > 1 ? args->scalarInput[1] : 0, 0);
    break;
  case 5:
    ret = readRegister(args);
    break;
  case 6:     // abort channel: pending reads end
    if (fChannel == CBH_SAHARA) bb_cancel_sahara_start(args, this);
    bb_abort_reads(fChannel, this, kIOReturnAborted);
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    break;
  case 7:     // start channel
    if (fChannel == CBH_SAHARA && bb_async(args)) {
      ret = bb_queue_sahara_start(args, this);
      break;
    }
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    break;
  case 9:     // map shared memory: nothing here reads it
  case 10:    // unmap
  case 12:    // deregister time event
    if (bb_async(args)) bb_reply(args, kIOReturnSuccess, 0);
    break;
  case 11:    // register time event: none is ever sent
    break;
  default:    // 8 time sync: no time base behind this channel
    printf("COACHZ baseband: channel %s selector %u unsupported\\n", cbh_published[fChannel], selector);
    ret = kIOReturnUnsupported;
    break;
  }
  return ret;
}""",
        "AppleBasebandPCIUserClient::externalMethod",
    )

    source.write_text(bb_text)

    matches = sorted((tree / "build/xnu/ios-obj").glob("**/IOPlatformExpert.cpo.json"))
    if len(matches) != 1:
        raise SystemExit(f"Expected one IOPlatformExpert.cpo.json compile record, found {len(matches)}")
    record = json.loads(matches[0].read_text().strip().rstrip(","))
    obj = output / "coachz_baseband.o"
    flags = [
        "-mgeneral-regs-only",
        "-Wall", "-Wextra",
        "-DCBS_CHIP_ID=0x000e50e1u",
        "-DQCOM_BASEBAND_MODEM_RX_ENDPOINT=2u",
        "-DQCOM_BASEBAND_MODEM_TX_ENDPOINT=16u",
        "-DQCOM_BASEBAND_DL_MAX_DATAGRAMS=16u",
        "-DQCOM_BASEBAND_DL_MAX_BYTES=14336u",
        "-DQCOM_BASEBAND_DAP_FIRST=5u",
        "-DQCOM_BASEBAND_DAP_SECOND=0u",
        "-DQCOM_BASEBAND_WDA_READBACK=1",
    ]
    builder.compile_source(record, tree, source, obj, output, True, [stage], flags)
    registration = tree / "kits/zijin/ZijinModem/BasebandRegistration.cpp"
    init = output / "BasebandRegistration.o"
    builder.compile_source(record, tree, registration, init, output, False, [stage])
    return obj, init


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, required=True)
    tree = parser.parse_args().tree.resolve()
    output = tree / "build/zijin-modem"
    output.mkdir(parents=True, exist_ok=True)
    spec = importlib.util.spec_from_file_location("touch_build", Path(__file__).with_name("build-touch.py"))
    builder = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(builder)
    recipe = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json"
    record = json.loads(recipe.read_text().strip().rstrip(","))
    package = tree / "kits/zijin/ZijinModem"
    wifi_package = tree / "kits/zijin/ZijinWifi"
    objects = []
    for name in STRICT_SOURCES:
        obj = output / (Path(name).stem + ".o")
        objects.append(obj)
        builder.compile_source(record, tree, package / name, obj, output, False, [package, wifi_package], ["-Wall", "-Wextra"])
    for name in PORTED_SOURCES:
        obj = output / (Path(name).stem + ".o")
        objects.append(obj)
        builder.compile_source(record, tree, package / name, obj, output, False, [package, wifi_package], ["-Wno-everything"])
    objects.extend(build_qcom_baseband(builder, tree, output))
    archive = output / "libZijinModem.a"
    archive.unlink(missing_ok=True)
    builder.run(["xcrun", "ar", "rcs", archive, *objects], output, "archive")
    print(archive)


if __name__ == "__main__":
    main()
