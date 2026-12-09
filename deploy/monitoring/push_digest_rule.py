"""Create (or update) the new-series digest alert: the pmde-digest-email
contact point (the pmde-email address, resolve messages off) and the rule
pmde-new-series-digest in the "pmde" group, as in alerts.yaml.

  GRAFANA_URL=https://<stack>.grafana.net GRAFANA_TOKEN=glsa_... \
      python deploy/monitoring/push_digest_rule.py [--dry-run]

The address is copied from the existing pmde-email contact point inside
Grafana; neither it nor the token is printed. Standard library only.
"""
import json
import os
import sys
import urllib.error
import urllib.request

RULE = {
    "uid": "pmde-new-series-digest",
    "title": "New Kalshi series digest",
    "condition": "C",
    "data": [
        {"refId": "A", "relativeTimeRange": {"from": 600, "to": 0}, "datasourceUid": "grafanacloud-prom",
         "model": {"expr": 'opens_new_series_digest{job="pmde-scan"}', "instant": True, "intervalMs": 1000,
                   "maxDataPoints": 43200, "range": False, "refId": "A"}},
        {"refId": "C", "datasourceUid": "__expr__",
         "model": {"conditions": [{"evaluator": {"params": [0], "type": "gt"}}], "expression": "A",
                   "intervalMs": 1000, "maxDataPoints": 43200, "refId": "C", "type": "threshold"}},
    ],
    "noDataState": "OK",
    "execErrState": "Error",
    "for": "0s",
    "annotations": {
        "description": "#{{ $labels.rank }} {{ $labels.series }} ({{ $labels.title }}): {{ $labels.events_per_day }} "
                       "events a day; spread an hour after the first quote {{ $labels.spread_1h }}; mechanical opening "
                       "{{ $labels.mechanical }}; public settlement source {{ $labels.public_source }}; first quote "
                       "{{ $labels.first_quote }}. Full digest: opens/digest/<day>.md on the droplet.",
        "summary": "New series digest #{{ $labels.rank }}: {{ $labels.series }}",
    },
    "labels": {"service": "pmde", "severity": "info"},
    "isPaused": False,
    "notification_settings": {"receiver": "pmde-digest-email", "group_by": ["alertname"], "group_wait": "2m",
                              "group_interval": "1h", "repeat_interval": "30d"},
}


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


def main():
    dry = "--dry-run" in sys.argv
    code, cps = call("GET", "/api/v1/provisioning/contact-points")
    if code != 200:
        sys.exit(f"cannot list contact points: {code} {cps}")
    src = next((c for c in cps if c["name"] == "pmde-email"), None)
    if src is None:
        sys.exit("no pmde-email contact point to copy the address from")
    cp = {"uid": "pmde-digest-email", "name": "pmde-digest-email", "type": "email",
          "settings": {"addresses": src["settings"]["addresses"], "singleEmail": True}, "disableResolveMessage": True}
    have = next((c for c in cps if c.get("uid") == "pmde-digest-email"), None)
    code, base = call("GET", "/api/v1/provisioning/alert-rules/pmde-new-series-quoted")
    if code != 200:
        sys.exit(f"cannot read pmde-new-series-quoted (for its folder and group): {code} {base}")
    body = dict(RULE, orgID=1, folderUID=base["folderUID"], ruleGroup=base["ruleGroup"])
    code, existing = call("GET", "/api/v1/provisioning/alert-rules/" + RULE["uid"])
    if dry:
        print(f"contact point pmde-digest-email: {'update' if have else 'create'} (address copied from pmde-email)")
        print(f"rule {RULE['uid']}: {'update' if code == 200 else 'create'} in group {base['ruleGroup']}")
        return
    if have:
        code, out = call("PUT", "/api/v1/provisioning/contact-points/pmde-digest-email", cp)
    else:
        code, out = call("POST", "/api/v1/provisioning/contact-points", cp)
    print(code, out if code >= 300 else "contact point pmde-digest-email in place")
    if code >= 300:
        sys.exit(1)
    code, _ = call("GET", "/api/v1/provisioning/alert-rules/" + RULE["uid"])
    if code == 200:
        code, out = call("PUT", "/api/v1/provisioning/alert-rules/" + RULE["uid"], body)
    else:
        code, out = call("POST", "/api/v1/provisioning/alert-rules", body)
    print(code, out if code >= 300 else f"rule {RULE['uid']} in place")


if __name__ == "__main__":
    main()
