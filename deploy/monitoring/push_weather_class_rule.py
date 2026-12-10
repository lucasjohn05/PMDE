"""Create (or update) the weather-class alert: the pmde-weather-class
contact point (email to the pmde-email address, subject the alert's
title, resolve messages off) and the rule pmde-weather-class in the
"pmde" group, as in alerts.yaml. Email only (user, 2026-12-10).

  GRAFANA_URL=... GRAFANA_TOKEN=... \
      python deploy/monitoring/push_weather_class_rule.py [--dry-run | --test]

--test sends one test email through the contact point already in
Grafana, shaped like a real alert and marked TEST. The address is copied
from pmde-email inside Grafana and never printed. Standard library only.
"""
import json
import os
import sys
import urllib.error
import urllib.request

NAME = "pmde-weather-class"

SUMMARY = "\U0001F6A8 WEATHER-CLASS MARKET: {{ $labels.series }} ({{ $labels.title }})"
DESCRIPTION = (
    "Events per day: {{ $labels.events_per_day }}\n"
    "Strikes per event (median): {{ $labels.strikes }}\n"
    "Spread an hour after the first quote: {{ $labels.spread_1h }}\n"
    "First quote: {{ $labels.first_quote }}\n"
    "Opening looked mechanical: {{ $labels.mechanical }}\n"
    "Settlement source: {{ $labels.source }}\n"
    "Market: {{ $labels.url }}"
)

RULE = {
    "uid": NAME,
    "title": "Weather-class market",
    "condition": "C",
    "data": [
        {"refId": "A", "relativeTimeRange": {"from": 600, "to": 0}, "datasourceUid": "grafanacloud-prom",
         "model": {"expr": 'opens_weather_class{job="pmde-scan"}', "instant": True, "intervalMs": 1000,
                   "maxDataPoints": 43200, "range": False, "refId": "A"}},
        {"refId": "C", "datasourceUid": "__expr__",
         "model": {"conditions": [{"evaluator": {"params": [0], "type": "gt"}}], "expression": "A",
                   "intervalMs": 1000, "maxDataPoints": 43200, "refId": "C", "type": "threshold"}},
    ],
    "noDataState": "OK",
    "execErrState": "Error",
    "for": "0s",
    "annotations": {"summary": SUMMARY, "description": DESCRIPTION},
    "labels": {"service": "pmde", "severity": "critical"},
    "isPaused": False,
    # One email per series; the scanner exposes a series for a day and
    # never again, so the repeat interval only has to outlast that.
    "notification_settings": {"receiver": NAME, "group_by": ["alertname", "series"], "group_wait": "30s",
                              "group_interval": "5m", "repeat_interval": "30d"},
}

# One alert per email (grouped by series), so these show it alone.
SUBJECT = "{{ range .Alerts }}{{ .Annotations.summary }}{{ end }}"
MESSAGE = "{{ range .Alerts }}{{ .Annotations.summary }}\n\n{{ .Annotations.description }}{{ end }}"


def call(method, path, body=None):
    req = urllib.request.Request(
        os.environ["GRAFANA_URL"].rstrip("/") + path, method=method,
        data=json.dumps(body).encode() if body is not None else None,
        headers={"Authorization": "Bearer " + os.environ["GRAFANA_TOKEN"], "Content-Type": "application/json",
                 "X-Disable-Provenance": "true"},
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            raw = r.read()
            return r.status, json.loads(raw) if raw else None
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()[:500]


def contact_point(addresses):
    return {"uid": NAME, "name": NAME, "type": "email", "disableResolveMessage": True,
            "settings": {"addresses": addresses, "singleEmail": True, "subject": SUBJECT, "message": MESSAGE}}


def test():
    """One test email, shaped like a real alert, marked TEST."""
    alert = {
        "labels": {"alertname": RULE["title"], "series": "KXTESTWEATHER", "severity": "critical", "service": "pmde"},
        "annotations": {
            "summary": "[TEST] \U0001F6A8 WEATHER-CLASS MARKET: KXTESTWEATHER (TEST - not a real market)",
            "description": "TEST ONLY: a test of the pmde-weather-class alert. Nothing has fired; "
                           "the values below are made up.\n\n"
                           "Events per day: 24\nStrikes per event (median): 6\n"
                           "Spread an hour after the first quote: 12c\n"
                           "First quote: KXTESTWEATHER-26DEC10H15-T40 40c x 25 / 50c x 25\n"
                           "Opening looked mechanical: no\nSettlement source: NWS https://www.weather.gov/\n"
                           "Market: https://kalshi.com/markets/kxtempnychs",
        },
    }
    # Grafana 13 removed /api/alertmanager/grafana/config/api/v1/receivers/test;
    # the receivers app API tests one stored integration.
    code, fs = call("GET", "/api/frontend/settings")
    if code != 200:
        sys.exit(f"cannot read the stack's namespace: {code}")
    base = f"/apis/notifications.alerting.grafana.app/v1beta1/namespaces/{fs['namespace']}/receivers"
    code, rs = call("GET", base)
    if code != 200:
        sys.exit(f"cannot list receivers: {code} {rs}")
    rcv = next((r for r in rs["items"] if r["spec"]["title"] == NAME), None)
    if rcv is None:
        sys.exit(f"contact point {NAME} not in Grafana yet")
    for i in rcv["spec"]["integrations"]:
        body = {"integration": {"uid": i["uid"], "type": i["type"], "version": i.get("version"),
                                "settings": i["settings"], "disableResolveMessage": True}, "alert": alert}
        code, out = call("POST", f"{base}/{rcv['metadata']['name']}/test", body)
        print(i["type"], code, out)


def main():
    dry = "--dry-run" in sys.argv
    code, cps = call("GET", "/api/v1/provisioning/contact-points")
    if code != 200:
        sys.exit(f"cannot list contact points: {code} {cps}")
    src = next((c for c in cps if c["name"] == "pmde-email"), None)
    if src is None:
        sys.exit("no pmde-email contact point to copy the address from")
    addresses = src["settings"]["addresses"]
    if "--test" in sys.argv:
        test()
        return
    have = any(c.get("uid") == NAME for c in cps)
    code, base = call("GET", "/api/v1/provisioning/alert-rules/pmde-new-series-quoted")
    if code != 200:
        sys.exit(f"cannot read pmde-new-series-quoted (for its folder and group): {code} {base}")
    body = dict(RULE, orgID=1, folderUID=base["folderUID"], ruleGroup=base["ruleGroup"])
    rcode, _ = call("GET", "/api/v1/provisioning/alert-rules/" + NAME)
    if dry:
        print(f"contact point {NAME} (email): {'update' if have else 'create'} (address copied from pmde-email)")
        print(f"rule {NAME}: {'update' if rcode == 200 else 'create'} in group {base['ruleGroup']}, severity critical")
        return
    cp = contact_point(addresses)
    if have:
        code, out = call("PUT", "/api/v1/provisioning/contact-points/" + NAME, cp)
    else:
        code, out = call("POST", "/api/v1/provisioning/contact-points", cp)
    print(code, out if code >= 300 else f"contact point {NAME} in place")
    if code >= 300:
        sys.exit(1)
    if rcode == 200:
        code, out = call("PUT", "/api/v1/provisioning/alert-rules/" + NAME, body)
    else:
        code, out = call("POST", "/api/v1/provisioning/alert-rules", body)
    print(code, out if code >= 300 else f"rule {NAME} in place")


if __name__ == "__main__":
    main()
