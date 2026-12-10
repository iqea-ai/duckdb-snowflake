#!/usr/bin/env bash
#
# rotate-ci-oauth-token.sh - mint a new Snowflake OAuth refresh token and store
# it as GitHub Actions secrets for .github/workflows/test-with-snowflake.yml.
#
# Why: CI mints a short-lived access token per run from a long-lived refresh
# token. Snowflake refresh tokens last at most 90 days, so the repo owner runs
# this script on their own machine about every 80 days.
#
# What it does: reads the OAuth client id/secret from Snowflake (via the `snow`
# CLI), walks you through the browser consent step, exchanges the authorization
# code for a refresh token, proves the token works (SQL API: current_user and
# current_role), then stores four repo secrets with `gh secret set`.
#
# Secret values are never printed and never passed as command-line arguments to
# gh or curl. Token endpoint responses (which contain the refresh and access
# tokens) are written briefly to files in a private temporary directory (mode
# 700); an EXIT trap removes that directory on every exit path, including
# errors. Nothing account-specific is hard-coded: all
# inputs come from flags or environment variables.
set -euo pipefail

REDIRECT_URI='https://localhost/cb'

usage() {
  cat <<'USAGE'
Usage: rotate-ci-oauth-token.sh [options]

Inputs (flag, or the environment variable shown):
  --account    ID   SNOWFLAKE_ACCOUNT    Account identifier (host: <id>.snowflakecomputing.com)
  --connection NAME SNOW_CONNECTION      `snow` CLI connection; its role must be allowed to
                                         call SYSTEM$SHOW_OAUTH_CLIENT_SECRETS
  --integration N   OAUTH_INTEGRATION    Security integration name (letters, digits, _)
  --user       NAME OAUTH_USER           Snowflake login name that will consent; stored as
                                         the SNOWFLAKE_OAUTH_USER secret
  --role       ROLE OAUTH_ROLE           Session role (default: PUBLIC)
  --repo   OWNER/R  GH_REPO              Target repo (default: iqea-ai/duckdb-snowflake)
  -h, --help                             Show this help

Stores these GitHub secrets: SNOWFLAKE_OAUTH_USER, SNOWFLAKE_OAUTH_CLIENT_ID,
SNOWFLAKE_OAUTH_CLIENT_SECRET, SNOWFLAKE_OAUTH_REFRESH_TOKEN.
USAGE
}

SNOWFLAKE_ACCOUNT="${SNOWFLAKE_ACCOUNT:-}"
SNOW_CONNECTION="${SNOW_CONNECTION:-}"
OAUTH_INTEGRATION="${OAUTH_INTEGRATION:-}"
OAUTH_USER="${OAUTH_USER:-}"
OAUTH_ROLE="${OAUTH_ROLE:-PUBLIC}"
GH_REPO="${GH_REPO:-iqea-ai/duckdb-snowflake}"

while [ $# -gt 0 ]; do
  case "$1" in
    --account)     SNOWFLAKE_ACCOUNT="${2:?--account needs a value}"; shift 2 ;;
    --connection)  SNOW_CONNECTION="${2:?--connection needs a value}"; shift 2 ;;
    --integration) OAUTH_INTEGRATION="${2:?--integration needs a value}"; shift 2 ;;
    --user)        OAUTH_USER="${2:?--user needs a value}"; shift 2 ;;
    --role)        OAUTH_ROLE="${2:?--role needs a value}"; shift 2 ;;
    --repo)        GH_REPO="${2:?--repo needs a value}"; shift 2 ;;
    -h|--help)     usage; exit 0 ;;
    *) echo "Unknown option: $1" >&2; usage >&2; exit 2 ;;
  esac
done

die() { echo "ERROR: $*" >&2; exit 1; }

# Private scratch directory for HTTP response bodies; removed on every exit.
WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

for cmd in snow gh jq curl; do
  command -v "$cmd" >/dev/null 2>&1 || die "required command not found: $cmd"
done
for v in SNOWFLAKE_ACCOUNT SNOW_CONNECTION OAUTH_INTEGRATION OAUTH_USER; do
  [ -n "${!v}" ] || { usage >&2; die "missing required input: $v"; }
done
[[ "$OAUTH_INTEGRATION" =~ ^[A-Za-z0-9_]+$ ]] \
  || die "OAUTH_INTEGRATION must match ^[A-Za-z0-9_]+\$"
[[ "$OAUTH_ROLE" =~ ^[A-Za-z0-9_]+$ ]] \
  || die "OAUTH_ROLE must match ^[A-Za-z0-9_]+\$"

BASE_URL="https://${SNOWFLAKE_ACCOUNT}.snowflakecomputing.com"
urlenc() { printf '%s' "$1" | jq -sRr @uri; }
urldec() { local s="${1//+/ }"; printf '%b' "${s//%/\\x}"; }

# Print only the HTTP status and Snowflake's error/message fields of a failed call.
report_failure() { # $1=what $2=http_code $3=body_file
  echo "ERROR: $1 failed: HTTP ${2:-none}" >&2
  jq -r '"  error: \(.error // "n/a")  message: \(.message // .error_description // "n/a")"' "$3" 2>/dev/null >&2 || true
  rm -f "$3"
  exit 1
}

# 1. Client id and secret. The function returns a JSON string; `snow --format
# json` nests it as the single column value of the single row.
echo "Reading OAuth client credentials for integration ${OAUTH_INTEGRATION}..."
INT_UPPER="$(printf '%s' "$OAUTH_INTEGRATION" | tr '[:lower:]' '[:upper:]')"
SECRETS_JSON="$(snow sql -c "$SNOW_CONNECTION" --format json \
  -q "SELECT SYSTEM\$SHOW_OAUTH_CLIENT_SECRETS('${INT_UPPER}')" \
  | jq -c '.[0] | to_entries[0].value | if type=="string" then fromjson else . end')" \
  || die "could not read client secrets via snow (check connection, role, integration name)"
CLIENT_ID="$(jq -r '(.OAUTH_CLIENT_ID // .oauth_client_id) // empty' <<<"$SECRETS_JSON")"
CLIENT_SECRET="$(jq -r '(.OAUTH_CLIENT_SECRET // .oauth_client_secret) // empty' <<<"$SECRETS_JSON")"
unset SECRETS_JSON
[ -n "$CLIENT_ID" ] && [ -n "$CLIENT_SECRET" ] || die "client id/secret missing from Snowflake response"

# Snowflake requires client id and secret URL-encoded separately before basic auth.
# curl reads the credential from stdin so it never appears in the process list.
basic_auth_config() {
  printf 'user = "%s:%s"\n' "$(urlenc "$CLIENT_ID")" "$(urlenc "$CLIENT_SECRET")"
}

token_request() { # $1=what, rest = --data-urlencode args; sets TOKEN_BODY (json)
  local what="$1"; shift
  local body code
  body="$(mktemp "${WORK_DIR}/body.XXXXXX")"
  code="$(basic_auth_config | curl -sS -K - -o "$body" -w '%{http_code}' \
    -X POST "${BASE_URL}/oauth/token-request" "$@" || true)"
  [ "$code" = "200" ] || report_failure "$what" "$code" "$body"
  TOKEN_BODY="$(cat "$body")"
  rm -f "$body"
}

# 3. Authorize URL (client id is not secret).
SCOPE="session:role:${OAUTH_ROLE} refresh_token"
AUTH_URL="${BASE_URL}/oauth/authorize?response_type=code&client_id=$(urlenc "$CLIENT_ID")&redirect_uri=$(urlenc "$REDIRECT_URI")&scope=$(urlenc "$SCOPE")"
cat <<MSG

1. Open this URL in a browser:

   ${AUTH_URL}

2. Sign in as ${OAUTH_USER} and approve (keep the refresh-token option on).
3. The browser then fails to load ${REDIRECT_URI}?code=... That is expected.
   Copy the whole address-bar URL (or just the code value) and paste it below.
   Input is hidden.

MSG
printf 'Paste URL or code: '
read -r -s PASTED
echo
[ -n "$PASTED" ] || die "nothing pasted"
if [[ "$PASTED" == *code=* ]]; then
  CODE="${PASTED#*code=}"
  CODE="${CODE%%&*}"
  CODE="${CODE%%#*}"
else
  CODE="$PASTED"
fi
unset PASTED
CODE="$(urldec "$CODE")"

# 4. Authorization code -> refresh token.
token_request "authorization code exchange" \
  --data-urlencode "grant_type=authorization_code" \
  --data-urlencode "code=${CODE}" \
  --data-urlencode "redirect_uri=${REDIRECT_URI}"
unset CODE
REFRESH_TOKEN="$(jq -r '.refresh_token // empty' <<<"$TOKEN_BODY")"
TOKEN_BODY=""
[ -n "$REFRESH_TOKEN" ] || die "no refresh_token in response (did you keep the refresh-token consent on?)"

# 5. Prove it: refresh -> access token -> SQL API.
token_request "refresh token exchange" \
  --data-urlencode "grant_type=refresh_token" \
  --data-urlencode "refresh_token=${REFRESH_TOKEN}"
ACCESS_TOKEN="$(jq -r '.access_token // empty' <<<"$TOKEN_BODY")"
TOKEN_BODY=""
[ -n "$ACCESS_TOKEN" ] || die "no access_token in refresh response"

BODY_FILE="$(mktemp "${WORK_DIR}/body.XXXXXX")"
HTTP_CODE="$(printf 'header = "Authorization: Bearer %s"\n' "$ACCESS_TOKEN" | \
  curl -sS -K - -o "$BODY_FILE" -w '%{http_code}' \
    -X POST "${BASE_URL}/api/v2/statements" \
    -H 'Content-Type: application/json' \
    -H 'Accept: application/json' \
    -H 'X-Snowflake-Authorization-Token-Type: OAUTH' \
    -d '{"statement":"select current_user(), current_role()"}' || true)"
unset ACCESS_TOKEN
[ "$HTTP_CODE" = "200" ] || report_failure "SQL API check" "$HTTP_CODE" "$BODY_FILE"
GOT_USER="$(jq -r '.data[0][0] // empty' "$BODY_FILE")"
GOT_ROLE="$(jq -r '.data[0][1] // empty' "$BODY_FILE")"
rm -f "$BODY_FILE"
echo "Token works. Snowflake reports user=${GOT_USER} role=${GOT_ROLE}"

lc() { printf '%s' "$1" | tr '[:upper:]' '[:lower:]'; }
[ "$(lc "$GOT_USER")" = "$(lc "$OAUTH_USER")" ] \
  || die "authenticated user (${GOT_USER}) differs from OAUTH_USER; nothing stored"
[ "$(lc "$GOT_ROLE")" = "$(lc "$OAUTH_ROLE")" ] \
  || die "session role (${GOT_ROLE}) differs from OAUTH_ROLE; nothing stored"

# 6. Store secrets. Values go through stdin, never argv.
set_secret() { # $1=name $2=value
  printf '%s' "$2" | gh secret set "$1" --repo "$GH_REPO" >/dev/null \
    || die "gh secret set failed for $1"
  echo "  stored: $1"
}
echo "Storing secrets in ${GH_REPO}:"
set_secret SNOWFLAKE_OAUTH_USER "$OAUTH_USER"
set_secret SNOWFLAKE_OAUTH_CLIENT_ID "$CLIENT_ID"
set_secret SNOWFLAKE_OAUTH_CLIENT_SECRET "$CLIENT_SECRET"
set_secret SNOWFLAKE_OAUTH_REFRESH_TOKEN "$REFRESH_TOKEN"

if EXPIRY="$(date -v+90d +%Y-%m-%d 2>/dev/null)"; then :; else EXPIRY="$(date -d '+90 days' +%Y-%m-%d)"; fi
echo "Done. Refresh token expires in at most 90 days. Rotate again by ${EXPIRY} (earlier is safer)."
