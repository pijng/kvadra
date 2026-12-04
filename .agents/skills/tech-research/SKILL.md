---
name: tech-research
description: Analyse an external project, library, model or dataset for Kvadra (ESP32-S3 firmware in plain C on ESP-IDF) and report facts the parent can decide on — what it produces, exact interfaces, resources, licences, maturity, what we would have to build. Use when asked to "разобрать", "проанализировать", "ресерч" a repo/URL/technology.
---

# Researching external projects

The parent decides; you collect verifiable facts. Our constraints for every verdict: ESP32-S3
(240 MHz × 2, 512 KB SRAM, 8 MB PSRAM, 16 MB flash), ESP-IDF 5.5, plain C, no Arduino /
ESPHome runtime, a product that may become commercial, Russian UI and voice.

## How

- Read the real sources: README, docs, the code paths that do the work, export/training
  scripts, release assets, licence files, model cards. GitHub raw files, the GitHub API and
  Hugging Face APIs are fine. Do not clone into the repository; scratch work goes to `/tmp/<name>`.
- Measure instead of quoting when cheap: parse model files (sizes, params, ops, MACs), run a
  small smoke test of the pipeline on the host.
- Every fact gets a source (file path + line or URL). Anything derived or guessed is marked
  `[inferred]`. Note discrepancies between docs and code explicitly.
- Licences per component: code, weights, datasets, tools used to make data; flag anything
  non-commercial or copyleft (GPL code must not be copied into the firmware).

## Report structure (Markdown)

1. What it is and what artifact it produces (format, size).
2. Exact interfaces: inputs/outputs, data formats, parameters we must reproduce.
3. Runtime cost on our hardware: compute, RAM, flash; dependencies; existing ESP32 support.
4. How to adapt it to our case (e.g. Russian): what is language/region-specific, what we supply.
5. Licences table.
6. Maturity: last commits, stars, issues, measured quality claims.
7. Bottom line: fit or not, blockers, a concrete step list and the components we would write.

Write the full report to a file (the parent saves it under `docs/research/<topic>.md`) and
return the path plus a short verdict. Never return only section titles.
