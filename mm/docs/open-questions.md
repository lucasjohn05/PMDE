# Open questions

What could not be confirmed from Kalshi's docs or a live response, the
assumption used instead, and what would settle it. Resolved items move to
the bottom with how they were resolved.

## Open

### Q1. The gas model does not write a params file yet

`CLAUDE.md` says the gas model writes a daily params file (mean, sigma,
optionally df). It does not: `gas/paper/predict.py` produces a grid of
monotone probabilities `P(change > c)` for c in -8..+8 cents from per-threshold
logistic models (`gas/paper/model.json`), not a parametric distribution. And
`gas/` is excluded from git, so this repo cannot depend on its code.
**Assumption.** ladder-mm defines the params file (`docs/model-params.md`,
Step 3) and reads only that. Until the gas model writes it,
`analysis/baseline_params.py` writes a naive one (mean = the last published
AAA value, sigma from recent daily changes) so replay runs end to end.
**To settle.** The gas model writes the file, or ladder-mm also reads a grid.
