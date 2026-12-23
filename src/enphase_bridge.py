#!/usr/bin/env python3
"""ampee Enphase Envoy bridge — read your Enphase system LOCALLY and push to ampee in real time.

WHY THIS EXISTS: the Enphase CLOUD API (what "Connect Enphase" uses) only gives ampee a reading
every few minutes and is capped at 1,000 calls/month on the free tier — too slow and too few for
real surplus charging. Your Envoy gateway serves the SAME data on your home network, live (~1s),
with no cloud quota. This bridge reads the Envoy's local `/production.json` and forwards it to
ampee's push feed every ~15s, so ampee follows your solar closely and charges on real surplus.

Run it on any always-on device on the same network as the Envoy (a computer, NAS, or ~$35 Pi).
Only the readings leave your LAN; charging control stays in the ampee cloud as usual.

WHAT YOU NEED
  • Your Envoy's IP on your home network (your router's device list, or the Enphase app).
  • Your Enlighten (Enphase) login email + password — used ONCE to mint a local Envoy token
    (modern Envoys require it). The token is cached locally and lasts ~1 year; your password is
    never stored or sent to ampee.
  • Your ampee push key (ampk_...) — ampee app → Settings → Solar → Bring your own meter, or ask
    ampee support.

QUICK START
  pip install requests
  export AMPEE_API_KEY=ampk_xxx ENVOY_IP=192.168.1.50 \
         ENLIGHTEN_EMAIL=you@example.com ENLIGHTEN_PASSWORD='...'
  python enphase_bridge.py --dump     # one-shot: show what it reads + what it will send
  python enphase_bridge.py            # run it: pushes every ~15s

Sign conventions pushed to ampee (ChargeHQ-compatible, kW):
  production_kw        >= 0
  net_import_kw        + = importing from grid / - = exporting
  battery_discharge_kw + = discharging / - = charging     (flip with BATTERY_SIGN if --dump looks wrong)
  battery_soc          0.0–1.0
"""
import json
import os
import sys
import time
import xml.etree.ElementTree as ET

try:
    import requests
    import urllib3
    urllib3.disable_warnings(urllib3.exceptions.InsecureRequestWarning)  # Envoy uses a self-signed cert
except ImportError:
    sys.exit("Missing dependency: pip install requests")

# ── config (env, or a .env file next to this script) ────────────────────────────────────────────
# def _load_dotenv() -> None:
#     here = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".env")
#     if not os.path.exists(here):
#         return
#     for line in open(here, encoding="utf-8"):
#         line = line.strip()
#         if not line or line.startswith("#") or "=" not in line:
#             continue
#         k, v = line.split("=", 1)
#         os.environ.setdefault(k.strip(), v.strip().strip('"').strip("'"))

# _load_dotenv()

# AMPEE_API_KEY     = os.environ.get("AMPEE_API_KEY", "").strip()
# ENVOY_IP          = os.environ.get("ENVOY_IP", "").strip()
# ENLIGHTEN_EMAIL   = os.environ.get("ENLIGHTEN_EMAIL", "").strip()
# ENLIGHTEN_PASS    = os.environ.get("ENLIGHTEN_PASSWORD", "").strip()
# ENVOY_TOKEN       = os.environ.get("ENVOY_TOKEN", "").strip()       # optional: skip Enlighten if supplied
# ENVOY_SERIAL      = os.environ.get("ENVOY_SERIAL", "").strip()      # optional: else auto-read from info.xml
# POLL_INTERVAL_S   = float(os.environ.get("POLL_INTERVAL_S", "15"))
# BATTERY_SIGN      = os.environ.get("BATTERY_SIGN", "discharge_positive").strip()  # or charge_positive
# AMPEE_PUSH_URL    = os.environ.get("AMPEE_PUSH_URL", "https://api.ampee.io/push/solar-data").strip()
# TOKEN_CACHE       = os.environ.get("ENVOY_TOKEN_CACHE",
#                                    os.path.expanduser("~/.ampee_envoy_token")).strip()

def _die(msg: str):
    sys.exit(f"ampee-enphase-bridge: {msg}")

# ── Envoy local token (modern firmware requires a Bearer JWT, valid ~1 year) ─────────────────────
def _read_serial() -> str:
    if ENVOY_SERIAL:
        return ENVOY_SERIAL
    # /info.xml is unauthenticated on the Envoy and carries the gateway serial (<sn>).
    for scheme in ("https", "http"):
        try:
            r = requests.get(f"{scheme}://{ENVOY_IP}/info.xml", timeout=8, verify=False)
            if r.ok:
                sn = ET.fromstring(r.text).findtext(".//sn")
                if sn:
                    return sn.strip()
        except Exception:
            continue
    _die("couldn't read the Envoy serial from /info.xml — set ENVOY_SERIAL, and check ENVOY_IP.")

def _mint_token() -> str:
    if ENVOY_TOKEN:
        return ENVOY_TOKEN
    if not (ENLIGHTEN_EMAIL and ENLIGHTEN_PASS):
        _die("need ENLIGHTEN_EMAIL + ENLIGHTEN_PASSWORD (or a pre-made ENVOY_TOKEN) to read the Envoy.")
    serial = _read_serial()
    # 1) Enlighten session, 2) exchange it for a local Envoy token at entrez.
    s = requests.post("https://enlighten.enphaseenergy.com/login/login.json",
                      data={"user[email]": ENLIGHTEN_EMAIL, "user[password]": ENLIGHTEN_PASS}, timeout=15)
    if not s.ok:
        _die(f"Enlighten login failed (HTTP {s.status_code}) — check your Enphase email/password.")
    session_id = s.json().get("session_id")
    if not session_id:
        _die("Enlighten login returned no session_id — check your Enphase credentials.")
    t = requests.post("https://entrez.enphaseenergy.com/tokens", json={
        "session_id": session_id, "serial_num": serial, "username": ENLIGHTEN_EMAIL}, timeout=15)
    if not t.ok or not t.text.strip():
        _die(f"couldn't mint an Envoy token (HTTP {t.status_code}).")
    token = t.text.strip()
    try:
        with open(TOKEN_CACHE, "w", encoding="utf-8") as f:
            f.write(token)
        os.chmod(TOKEN_CACHE, 0o600)
    except Exception:
        pass
    return token

def _get_token(force: bool = False) -> str:
    if not force and os.path.exists(TOKEN_CACHE):
        try:
            cached = open(TOKEN_CACHE, encoding="utf-8").read().strip()
            if cached:
                return cached
        except Exception:
            pass
    return _mint_token()

# ── read the Envoy + map to ampee's ChargeHQ-shaped siteMeters ───────────────────────────────────
def _envoy_get(path: str, token: str):
    return requests.get(f"https://{ENVOY_IP}{path}",
                        headers={"Authorization": f"Bearer {token}"}, timeout=10, verify=False)

def read_production(token: str) -> dict:
    r = _envoy_get("/production.json?details=1", token)
    if r.status_code in (401, 403):               # token expired/invalid → mint a fresh one once
        token = _get_token(force=True)
        r = _envoy_get("/production.json?details=1", token)
    r.raise_for_status()
    return r.json()

def _pick(arr, mtype):
    for e in arr or []:
        if e.get("measurementType") == mtype:
            return e
    return None

def map_reading(pj: dict) -> dict:
    prod = pj.get("production") or []
    cons = pj.get("consumption") or []
    stor = pj.get("storage") or []

    # production: prefer the metered CT ("eim" / measurementType "production"), else the
    # microinverter sum ("inverters"). The eim entry is the production CT and is more accurate;
    # on some firmware it carries measurementType="production", on others only type="eim".
    p_meter = _pick(prod, "production") or next((e for e in prod if e.get("type") == "eim"), None)
    p_inv = next((e for e in prod if e.get("type") == "inverters"), None)
    production_w = (p_meter or p_inv or {}).get("wNow") or 0.0

    out = {"production_kw": max(0.0, production_w / 1000.0)}

    # grid: the "net-consumption" meter (+ import / - export) — present only on METERED Envoys.
    net = _pick(cons, "net-consumption")
    if net is not None and net.get("wNow") is not None:
        out["net_import_kw"] = net["wNow"] / 1000.0
    total = _pick(cons, "total-consumption")
    if total is not None and total.get("wNow") is not None:
        out["consumption_kw"] = max(0.0, total["wNow"] / 1000.0)

    # battery (if an Encharge/IQ battery is present).
    if stor:
        b = stor[0]
        w = b.get("wNow")
        if w is not None:
            kw = w / 1000.0
            out["battery_discharge_kw"] = kw if BATTERY_SIGN == "discharge_positive" else -kw
        pct = b.get("percentFull")
        if pct is not None:
            out["battery_soc"] = round(float(pct) / 100.0, 4)
    return out

def push(site_meters: dict) -> None:
    body = {"apiKey": AMPEE_API_KEY, "siteMeters": site_meters}
    r = requests.post(AMPEE_PUSH_URL, json=body, timeout=15)
    if not r.ok:
        raise RuntimeError(f"push failed HTTP {r.status_code}: {r.text[:200]}")

# ── main ─────────────────────────────────────────────────────────────────────────────────────────
def main() -> None:
    if not AMPEE_API_KEY.startswith("ampk_"):
        _die("AMPEE_API_KEY missing/invalid — paste your ampk_... push key from the ampee app.")
    if not ENVOY_IP:
        _die("ENVOY_IP not set — find the Envoy's IP in your router or the Enphase app.")
    dump = "--dump" in sys.argv

    token = _get_token()
    if dump:
        pj = read_production(token)
        print("=== raw production.json (channels) ===")
        for sect in ("production", "consumption", "storage"):
            for e in pj.get(sect) or []:
                print(f"  [{sect}] type={e.get('type')} measurementType={e.get('measurementType')} "
                      f"wNow={e.get('wNow')} pctFull={e.get('percentFull')}")
        sm = map_reading(pj)
        print("\n=== mapped siteMeters ampee will receive ===")
        print(json.dumps(sm, indent=2))
        print("\nSanity check mid-day, sun out: production_kw > 0; net_import_kw < 0 while exporting.")
        print("If net_import_kw is 0/absent, your Envoy has no consumption CT — production-only is fine.")
        return

    print(f"ampee Enphase bridge: pushing {ENVOY_IP} → ampee every {POLL_INTERVAL_S:.0f}s")
    fails = 0
    while True:
        try:
            sm = map_reading(read_production(token))
            push(sm)
            fails = 0
            print(f"pushed: {json.dumps(sm)}")
        except Exception as exc:  # noqa: BLE001 — keep the feed alive across transient blips
            fails += 1
            print(f"[warn] {exc}")
            if fails >= 5:
                print("[warn] 5 consecutive failures — check ENVOY_IP, that the device is on the same "
                      "network, and your push key.")
            token = _get_token(force=True) if "401" in str(exc) or "403" in str(exc) else token
        time.sleep(POLL_INTERVAL_S)

if __name__ == "__main__":
    main()
