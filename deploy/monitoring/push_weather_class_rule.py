"""Create (or update) the weather-class alert: the pmde-weather-class
contact point (email to the pmde-email address, plus Telegram, resolve
messages off) and the rule pmde-weather-class in the "pmde" group, as in
alerts.yaml.

  GRAFANA_URL=... GRAFANA_TOKEN=... TELEGRAM_BOT_TOKEN=... TELEGRAM_CHAT_ID=... \
      python deploy/monitoring/push_weather_class_rule.py [--dry-run | --test]

--test sends one test notification through both integrations of the
contact point already in Grafana (the stored secrets are used), shaped
like a real alert. Without TELEGRAM_BOT_TOKEN the contact point is email
only. The address, the bot token and the chat id are never printed.
Standard library only.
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
    # One notification per series; the scanner exposes a series for a
    # day and never again, so the repeat interval only has to outlast that.
    "notification_settings": {"receiver": NAME, "group_by": ["alertname", "series"], "group_wait": "30s",
                              "group_interval": "5m", "repeat_interval": "30d"},
}

# One alert per notification (grouped by series), so these show it alone.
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


def integrations(addresses):
    out = [{"uid": NAME + "-email", "name": NAME, "type": "email", "disableResolveMessage": True,
            "settings": {"addresses": addresses, "singleEmail": True, "subject": SUBJECT, "message": MESSAGE}}]
    if os.environ.get("TELEGRAM_BOT_TOKEN"):
        out.append({"uid": NAME + "-telegram", "name": NAME, "type": "telegram", "disableResolveMessage": True,
                    "settings": {"bottoken": os.environ["TELEGRAM_BOT_TOKEN"], "chatid": os.environ["TELEGRAM_CHAT_ID"],
                                 "message": MESSAGE, "parse_mode": "None", "disable_web_page_preview": True}})
    return out


def test(addresses):
    """One test notification, shaped like a real alert, to both integrations."""
    alert = {
        "labels": {"alertname": RULE["title"], "series": "KXTESTWEATHER", "severity": "critical", "service": "pmde"},
        "annotations": {
            "summary": "\U0001F6A8 WEATHER-CLASS MARKET: KXTESTWEATHER (TEST - not a real market)",
            "description": "This is a test of the pmde-weather-class alert; nothing has fired.\n"
                           "Events per day: 24\nStrikes per event (median): 6\n"
                           "Spread an hour after the first quote: 12c\n"
                           "First quote: KXTESTWEATHER-26DEC10H15-T40 40c x 25 / 50c x 25\n"
                           "Opening looked mechanical: no\nSettlement source: NWS https://www.weather.gov/\n"
                           "Market: https://kalshi.com/markets/kxhightny",
        },
    }
    # The stored integrations, by uid, so their stored secrets are used.
    code, cps = call("GET", "/api/v1/provisioning/contact-points?name=" + NAME)
    if code != 200 or not cps:
        sys.exit(f"contact point {NAME} not in Grafana yet: {code}")
    cfgs = [{"uid": c["uid"], "name": NAME, "type": c["type"], "settings": c["settings"],
             "disableResolveMessage": True} for c in cps]
    for c in cfgs:
        if c["type"] == "email":
            c["settings"]["addresses"] = addresses
    code, out = call("POST", "/api/alertmanager/grafana/config/api/v1/receivers/test",
                     {"alert": alert, "receivers": [{"name": NAME, "grafana_managed_receiver_configs": cfgs}]})
    if code >= 300:
        sys.exit(f"test failed: {code} {out}")
    for r in out.get("receivers", []):
        for g in r.get("grafana_managed_receiver_configs", []):
            print(g.get("name"), g.get("uid"), g.get("status"), g.get("error", ""))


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
        test(addresses)
        return
    if os.environ.get("TELEGRAM_BOT_TOKEN") and not os.environ.get("TELEGRAM_CHAT_ID"):
        sys.exit("TELEGRAM_BOT_TOKEN set without TELEGRAM_CHAT_ID")
    have = {c.get("uid") for c in cps}
    code, base = call("GET", "/api/v1/provisioning/alert-rules/pmde-new-series-quoted")
    if code != 200:
        sys.exit(f"cannot read pmde-new-series-quoted (for its folder and group): {code} {base}")
    body = dict(RULE, orgID=1, folderUID=base["folderUID"], ruleGroup=base["ruleGroup"])
    rcode, _ = call("GET", "/api/v1/provisioning/alert-rules/" + NAME)
    ints = integrations(addresses)
    if dry:
        for i in ints:
            print(f"contact point {NAME} / {i['type']}: {'update' if i['uid'] in have else 'create'}"
                  + (" (address copied from pmde-email)" if i["type"] == "email" else " (token and chat id from env)"))
        if not os.environ.get("TELEGRAM_BOT_TOKEN"):
            print("no TELEGRAM_BOT_TOKEN: email only")
        print(f"rule {NAME}: {'update' if rcode == 200 else 'create'} in group {base['ruleGroup']}, severity critical")
        return
    for i in ints:
        if i["uid"] in have:
            code, out = call("PUT", "/api/v1/provisioning/contact-points/" + i["uid"], i)
        else:
            code, out = call("POST", "/api/v1/provisioning/contact-points", i)
        print(code, out if code >= 300 else f"contact point {NAME} / {i['type']} in place")
        if code >= 300:
            sys.exit(1)
    if rcode == 200:
        code, out = call("PUT", "/api/v1/provisioning/alert-rules/" + NAME, body)
    else:
        code, out = call("POST", "/api/v1/provisioning/alert-rules", body)
    print(code, out if code >= 300 else f"rule {NAME} in place")


if __name__ == "__main__":
    main()
