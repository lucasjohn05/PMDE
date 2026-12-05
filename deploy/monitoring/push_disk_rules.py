"""Create (or update) the two disk alert rules: 80% (warning) and 90%
(critical) used, on pmde's data volume and on the gas paper trader's state
dir, emailed through the existing pmde-email contact point.

  GRAFANA_URL=https://<stack>.grafana.net GRAFANA_TOKEN=glsa_... \
      python deploy/monitoring/push_disk_rules.py [--dry-run]

The rules are in disk-rules.json next to this file (alerts.yaml holds the
same two, in the provisioning-file shape). They go in the existing "pmde"
rule group, in the folder of the existing pmde-bad-maker rule (PMDE).
The token needs the alerting provisioning permissions; it is read from the
environment and never printed. To paste the rules in by hand instead, see
docs/reference.md, "Disk".

Not run yet: no Grafana token is used by Claude (decision of 2026-12-05).
Standard library only.
"""
import json
import os
import pathlib
import sys
import urllib.error
import urllib.request

RULES = pathlib.Path(__file__).with_name("disk-rules.json")


def call(method, path, body=None):
    req = urllib.request.Request(
        os.environ["GRAFANA_URL"].rstrip("/") + path, method=method,
        data=json.dumps(body).encode() if body is not None else None,
        headers={"Authorization": "Bearer " + os.environ["GRAFANA_TOKEN"], "Content-Type": "application/json",
                 "X-Disable-Provenance": "true"},
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as r:
            return r.status, json.load(r)
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode()[:500]


def main():
    rules = json.loads(RULES.read_text(encoding="utf-8"))
    if "--dry-run" in sys.argv:
        print(json.dumps(rules, indent=1))
        return
    code, existing = call("GET", "/api/v1/provisioning/alert-rules/pmde-bad-maker")
    if code != 200:
        sys.exit(f"cannot read the existing pmde-bad-maker rule (for its folder): {code} {existing}")
    for r in rules:
        body = dict(r, orgID=1, folderUID=existing["folderUID"], ruleGroup=existing["ruleGroup"])
        code, _ = call("GET", f"/api/v1/provisioning/alert-rules/{r['uid']}")
        if code == 200:
            code, out = call("PUT", f"/api/v1/provisioning/alert-rules/{r['uid']}", body)
        else:
            code, out = call("POST", "/api/v1/provisioning/alert-rules", body)
        print(code, out if code >= 300 else f"rule {r['uid']} in place")


if __name__ == "__main__":
    main()
