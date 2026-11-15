#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 Andrii Myronov
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Upload a release's crash-report symbols (VIV-155) to Sentry.
#
#   SENTRY_AUTH_TOKEN=<org token> scripts/upload-symbols.sh <org> <project> [symbols-dir]
#
# Uploads everything the packaging scripts left under dist/symbols (a dSYM on
# macOS, a .debug file on Linux).  Needs sentry-cli on PATH:
#   https://docs.sentry.io/cli/installation/
# An org auth token already knows its region; a self-hosted Sentry also needs
# SENTRY_URL in the environment.
set -euo pipefail

ORG="${1:?usage: $0 <org> <project> [symbols-dir]}"
PROJECT="${2:?usage: $0 <org> <project> [symbols-dir]}"
DIR="${3:-dist/symbols}"

command -v sentry-cli >/dev/null || { echo "sentry-cli not found on PATH" >&2; exit 1; }
[[ -n "${SENTRY_AUTH_TOKEN:-}" ]] || { echo "Set SENTRY_AUTH_TOKEN first." >&2; exit 1; }
[[ -d "$DIR" ]] || { echo "$DIR does not exist; package a release first." >&2; exit 1; }

sentry-cli debug-files upload --org "$ORG" --project "$PROJECT" --wait "$DIR"
