#!/usr/bin/env python3
"""K1-RS16: replace per-read NtReadFile canaries with the ReadFileEx contract.

Evidence (retail XBE SHA-256 AA08EA21...): ordinal 232 NtUserIoApcDispatcher is
referenced only by 0022A1E8 (ReadFileEx) and 0022A239 (WriteFileEx). ReadFileEx
always calls NtReadFile(file, 0, NtUserIoApcDispatcher, completion, overlapped,
buffer, length, &offset). Its callers pass 00221F00 (stream manager, 00221E3A)
and 00217E50 (file copy, 0021A407). The dispatcher then calls
completion(error, bytes, overlapped), ret 12, from an alertable wait, and
SleepEx (002292D1) returns WAIT_IO_COMPLETION only for status C0.

Source only: no XDK, no Xbox. Event forms and other APC routines stay fenced.
"""
from __future__ import annotations
import argparse, hashlib, json, sys
from pathlib import Path

MARK = "K1-RS16-READFILEEX-SEMANTICS-20261226"
PARENT_SHA = "436c50fce4c729940cda098595501ad10fc307e810efbf9d7f8d76350a101680"
OLD_BUDGET = "#define PHASE4C_EXEC_BUDGET 96000000u"
NEW_BUDGET = "#define PHASE4C_EXEC_BUDGET 384000000u"
BOOT = '    trace("K1-RS15-BOUNDED-APC-CEILING-20261108 BOOT");'
ALLOW = '    if (strstr(line,"K1-RS15")) return true;'

STATE = '''static uint32_t s_k1v6LastBytes=0u;
/* K1-RS16: FIFO of completed ReadFileEx requests awaiting an alertable wait. */
#define K1RS16_APC_CAP 32u
struct K1RS16Apc
{
    uint32_t seq, routine, iosb, bytes, handle, offset, buffer;
};
static K1RS16Apc s_k1rs16Queue[K1RS16_APC_CAP];
static uint32_t s_k1rs16Head=0u;
static uint32_t s_k1rs16Count=0u;
static uint32_t s_k1rs16Queued=0u;
static uint32_t s_k1rs16Delivered=0u;
'''

PREDICATE = '''    /* K1-RS16: exact retail ReadFileEx form (0022A1E8), any file/offset/size.
       Event completion and every other APC routine remain hard-fenced. */
    const bool k1rs16ReadFileEx =
        eventToken == 0u &&
        apcRoutine == 0x800000E8u &&
        apcContext != 0u &&
        offsetVa != 0u;
    if (k1rs16ReadFileEx &&
        (phase4c_lookup_pack_func(apcContext) == NULL ||
         s_k1rs16Count >= K1RS16_APC_CAP))
    {
        sprintf(line,
            "K1-RS16 FENCE: completion=%08X translated=%u queued=%u",
            (unsigned int)apcContext,
            (unsigned int)(phase4c_lookup_pack_func(apcContext) != NULL),
            (unsigned int)s_k1rs16Count);
        trace(line);
        phase4c_escape(PHASE4C_BOUNDARY_STORAGE_IO, 0x800000DBu, savedEsp);
        return;
    }
'''

QUEUE = '''    /* K1-RS16: a successful request completes through its APC, short reads
       included. A failed request returns its error and never queues one. */
    if (k1rs16ReadFileEx && status == 0u)
    {
        K1RS16Apc* apc =
            &s_k1rs16Queue[(s_k1rs16Head + s_k1rs16Count) % K1RS16_APC_CAP];
        apc->seq = ++s_k1rs16Queued;
        apc->routine = apcContext;
        apc->iosb = ioStatusVa;
        apc->bytes = bytesRead;
        apc->handle = handleToken;
        apc->offset = offsetLow;
        apc->buffer = bufferVa;
        ++s_k1rs16Count;
        sprintf(line,
            "K1-RS16 QUEUE: seq=%u cb=%08X handle=%08X iosb=%08X off=%08X buffer=%08X len=%u bytes=%u",
            (unsigned int)apc->seq, (unsigned int)apcContext,
            (unsigned int)handleToken, (unsigned int)ioStatusVa,
            (unsigned int)offsetLow, (unsigned int)bufferVa,
            (unsigned int)length, (unsigned int)bytesRead);
        trace(line);
    }
'''

DELIVER = '''    /* K1-RS16: NtUserIoApcDispatcher. Deliver one completion per alertable
       user-mode wait, then end the wait with STATUS_USER_APC. */
    if (s_k1rs16Count != 0u && waitMode == 1u && alertable == 1u)
    {
        const K1RS16Apc apc = s_k1rs16Queue[s_k1rs16Head];
        const recomp_func_t completion = phase4c_lookup_pack_func(apc.routine);
        const uint32_t oldEax=eax,oldEbx=ebx,oldEcx=ecx;
        const uint32_t oldEdx=edx,oldEsi=esi,oldEdi=edi;
        const uint32_t oldSeh=g_seh_ebp;
        const uint32_t cbEsp=savedEsp-16u;
        if (completion == NULL || GUEST_READ32(apc.iosb) != 0u ||
            GUEST_READ32(apc.iosb + 4u) != apc.bytes ||
            savedEsp < 0x00880020u || savedEsp > 0x008BFFF0u)
        {
            trace("K1-RS16 FENCE: completion IOSB, routine or stack mismatch");
            phase4c_escape(PHASE4C_BOUNDARY_STORAGE_IO,0x80000063u,savedEsp);
            return;
        }
        s_k1rs16Head = (s_k1rs16Head + 1u) % K1RS16_APC_CAP;
        --s_k1rs16Count;                          /* consume before callback */
        GUEST_WRITE32(cbEsp,0u);                  /* synthetic return */
        GUEST_WRITE32(cbEsp+4u,0u);               /* dwErrorCode */
        GUEST_WRITE32(cbEsp+8u,apc.bytes);        /* bytes transferred */
        GUEST_WRITE32(cbEsp+12u,apc.iosb);        /* LPOVERLAPPED */
        if (s_accessFault) {
            phase4c_escape(PHASE4C_BOUNDARY_GUEST_FAULT,cbEsp,savedEsp);
            return;
        }
        g_esp=cbEsp;
        completion();
        if (s_accessFault || g_esp != savedEsp) {
            trace("K1-RS16 FENCE: guest callback fault or ret12 mismatch");
            phase4c_escape(PHASE4C_BOUNDARY_GUEST_FAULT,apc.routine,savedEsp);
            return;
        }
        eax=oldEax; ebx=oldEbx; ecx=oldEcx;
        edx=oldEdx; esi=oldEsi; edi=oldEdi;
        g_seh_ebp=oldSeh;
        ++s_k1rs16Delivered;
        ++s_phase6btKeDelayCallCount;
        ++s_phase6btKeDelaySuccessCount;
        sprintf(line,
            "K1-RS16 DELIVERED: seq=%u cb=%08X iosb=%08X bytes=%u delivered=%u pending=%u",
            (unsigned int)apc.seq, (unsigned int)apc.routine,
            (unsigned int)apc.iosb, (unsigned int)apc.bytes,
            (unsigned int)s_k1rs16Delivered, (unsigned int)s_k1rs16Count);
        trace(line);
        g_eax = 0x000000C0u; /* STATUS_USER_APC */
        g_esp = savedEsp;
        return;
    }
'''


def need(ok, msg):
    if not ok:
        raise ValueError(msg)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def once(text, old, new):
    need(text.count(old) == 1, "Expected exactly one: " + old.strip()[:70])
    return text.replace(old, new, 1)


def span(text, start, end, new):
    """Replace [start, end); both anchors must be unique, end stays."""
    need(text.count(start) == 1, "Start anchor: " + start.strip()[:70])
    a = text.index(start)
    b = text.find(end, a)
    need(b > a, "End anchor: " + end.strip()[:70])
    return text[:a] + new + text[b:]


def patch(code):
    need(MARK not in code, "RS16 already present")
    code = once(code, OLD_BUDGET, NEW_BUDGET)
    code = once(code, ALLOW, '    if (strstr(line,"K1-RS16")) return true;\n' + ALLOW)
    code = once(code, BOOT, BOOT + '\n    trace("' + MARK + ' BOOT");')
    code = once(code, "static uint32_t s_k1v6LastBytes=0u;\n", STATE)
    code = span(code, "    /* K1-V5 EXPERIMENT ONLY: admit the single",
                "if (eventToken != 0u || apcRoutine != 0u)\n{", PREDICATE)
    code = once(code, "    if (!k1V5ObservedApc)\n", "    if (!k1rs16ReadFileEx)\n")
    code = once(code, '    trace("K1-V5 EXPERIMENT: observed APC-form read admitted for REAL synchronous ReadFile + IOSB; APC NOT DISPATCHED");\n', "")
    code = span(code, "    /* V6: queue ONLY a real completed, hardware-observed read. */",
                "    ++s_phase5hNtReadFileCallCount;", QUEUE)
    code = span(code, "    /* V6: one-shot completion dispatch at the original alertable wait.",
                "    if (interval > 0)\n", DELIVER)
    need("k1V5ObservedApc" not in code and "s_k1v6Pending ||" not in code,
         "Old canary path survived")
    return code


def main():
    p = argparse.ArgumentParser()
    for key in ("parent", "manifest", "out", "out-manifest"):
        p.add_argument("--" + key, required=True, type=Path)
    a = p.parse_args()
    raw = a.parent.read_bytes()
    parent = json.loads(a.manifest.read_text(encoding="utf-8-sig"))
    need(sha(raw) == PARENT_SHA == parent.get("rs15_main_sha256"), "RS15 identity")
    tus = parent.get("64_true_tus_sha256", {})
    need(len(tus) == 64, "64 TrueTU hashes missing")
    for name, digest in tus.items():
        need(sha((a.parent.parent / "translated_shards" / name).read_bytes()) == digest,
             "TrueTU drift: " + name)
    text = raw.decode("utf-8").replace("\r\n", "\n")
    out = patch(text).replace("\n", "\r\n").encode("utf-8")
    meta = (json.dumps({
        "kind": "K1_RS16_READFILEEX_SEMANTICS",
        "parent_rs15_sha256": PARENT_SHA,
        "rs16_main_sha256": sha(out),
        "runtime_fingerprint": MARK,
        "execution_budget_ticks": 384000000,
        "guest_semantics_changed": True,
        "event_and_unknown_apc_forms_fenced": True,
        "hardware_verified": False,
        "64_true_tus_sha256": tus,
    }, indent=2) + "\n").encode("utf-8")
    for path, data in ((a.out, out), (a.out_manifest, meta)):
        need(not path.exists() or path.read_bytes() == data,
             "Refusing to change existing output " + str(path))
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    print("[K1-RS16] SOURCE PASS " + sha(out))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print("[K1-RS16] HARD FENCE " + str(exc), file=sys.stderr)
        sys.exit(1)
