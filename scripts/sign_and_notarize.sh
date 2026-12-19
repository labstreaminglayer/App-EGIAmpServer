#!/bin/bash
# =============================================================================
# Apple Code Signing and Notarization Script
# =============================================================================
# This script handles identity-based signing and notarization for macOS apps.
# It's designed to be called from CI (GitHub Actions) after the build.
#
# Usage:
#   ./scripts/sign_and_notarize.sh <path_to_app_dir_or_binary> [--notarize]
#
# Environment Variables (set in CI):
#   APPLE_CODE_SIGN_IDENTITY_APP  - Developer ID Application certificate name
#   APPLE_NOTARIZE_KEYCHAIN_PROFILE - notarytool credential profile name
#   ENTITLEMENTS_FILE             - Path to entitlements file (optional)
#
# Examples:
#   ./scripts/sign_and_notarize.sh build/install/EGIAmpServer.app
#   ./scripts/sign_and_notarize.sh build/install/EGIAmpServer.app --notarize
#   ./scripts/sign_and_notarize.sh packages/cli --notarize
# =============================================================================

set -e

APP_PATH="${1%/}"
DO_NOTARIZE=false

if [[ "$2" == "--notarize" ]]; then
    DO_NOTARIZE=true
fi

if [[ -z "$APP_PATH" ]]; then
    echo "Usage: $0 <path_to_app_dir_or_binary> [--notarize]"
    exit 1
fi

if [[ ! -e "$APP_PATH" ]]; then
    echo "Error: $APP_PATH does not exist"
    exit 1
fi

SIGN_IDENTITY="${APPLE_CODE_SIGN_IDENTITY_APP:--}"
TIMESTAMP_ARGS=()
if [[ "$SIGN_IDENTITY" != "-" ]]; then
    TIMESTAMP_ARGS=(--timestamp)
fi

ENTITLEMENTS_ARGS=()
if [[ -n "${ENTITLEMENTS_FILE}" && -f "${ENTITLEMENTS_FILE}" ]]; then
    ENTITLEMENTS_ARGS=(--entitlements "${ENTITLEMENTS_FILE}")
elif [[ -f "$(dirname "$0")/../app.entitlements" ]]; then
    ENTITLEMENTS_ARGS=(--entitlements "$(dirname "$0")/../app.entitlements")
fi

echo "=== Code Signing ==="
echo "Target: $APP_PATH"
echo "Identity: $SIGN_IDENTITY"
echo "Entitlements: ${ENTITLEMENTS_ARGS[*]:-none}"

if [[ -d "$APP_PATH" && "$APP_PATH" == *.app ]]; then
    codesign --force --deep --sign "$SIGN_IDENTITY" \
        --options runtime \
        ${TIMESTAMP_ARGS[@]+"${TIMESTAMP_ARGS[@]}"} \
        ${ENTITLEMENTS_ARGS[@]+"${ENTITLEMENTS_ARGS[@]}"} \
        "$APP_PATH"
    echo "Verifying signature..."
    codesign --verify --verbose "$APP_PATH"
elif [[ -d "$APP_PATH" ]]; then
    SIGNED_COUNT=0

    while IFS= read -r -d '' fw; do
        echo "Signing framework: $fw"
        codesign --force --deep --sign "$SIGN_IDENTITY" \
            --options runtime \
            ${TIMESTAMP_ARGS[@]+"${TIMESTAMP_ARGS[@]}"} \
            "$fw"
        codesign --verify --verbose "$fw"
        SIGNED_COUNT=$((SIGNED_COUNT + 1))
    done < <(find "$APP_PATH" -name "*.framework" -type d -print0)

    while IFS= read -r -d '' dylib; do
        echo "Signing dylib: $dylib"
        codesign --force --sign "$SIGN_IDENTITY" \
            --options runtime \
            ${TIMESTAMP_ARGS[@]+"${TIMESTAMP_ARGS[@]}"} \
            "$dylib"
        codesign --verify --verbose "$dylib"
        SIGNED_COUNT=$((SIGNED_COUNT + 1))
    done < <(find "$APP_PATH" -type f -name "*.dylib" ! -path "*.framework/*" -print0)

    while IFS= read -r -d '' bin; do
        if file -b "$bin" | grep -q "Mach-O.*executable"; then
            echo "Signing executable: $bin"
            codesign --force --sign "$SIGN_IDENTITY" \
                --options runtime \
                ${TIMESTAMP_ARGS[@]+"${TIMESTAMP_ARGS[@]}"} \
                ${ENTITLEMENTS_ARGS[@]+"${ENTITLEMENTS_ARGS[@]}"} \
                "$bin"
            codesign --verify --verbose "$bin"
            SIGNED_COUNT=$((SIGNED_COUNT + 1))
        fi
    done < <(find "$APP_PATH" -type f ! -name "*.dylib" ! -path "*.framework/*" -print0)

    if [[ "$SIGNED_COUNT" -eq 0 ]]; then
        echo "Error: No signable frameworks, dylibs, or Mach-O executables found in $APP_PATH"
        exit 1
    fi
elif [[ -f "$APP_PATH" ]]; then
    codesign --force --sign "$SIGN_IDENTITY" \
        --options runtime \
        ${TIMESTAMP_ARGS[@]+"${TIMESTAMP_ARGS[@]}"} \
        ${ENTITLEMENTS_ARGS[@]+"${ENTITLEMENTS_ARGS[@]}"} \
        "$APP_PATH"
    echo "Verifying signature..."
    codesign --verify --verbose "$APP_PATH"
else
    echo "Error: Unsupported target type: $APP_PATH"
    exit 1
fi

if [[ "$DO_NOTARIZE" == true ]]; then
    if [[ "$SIGN_IDENTITY" == "-" ]]; then
        echo "Warning: Cannot notarize with ad-hoc signature. Skipping notarization."
        exit 0
    fi

    if [[ -z "$APPLE_NOTARIZE_KEYCHAIN_PROFILE" ]]; then
        echo "Error: APPLE_NOTARIZE_KEYCHAIN_PROFILE not set"
        exit 1
    fi

    echo ""
    echo "=== Notarizing ==="

    WORK_TMP=$(mktemp -d)
    trap 'rm -rf "$WORK_TMP"' EXIT

    BASENAME=$(basename "$APP_PATH")
    ZIP_PATH="$WORK_TMP/${BASENAME%.*}_notarize.zip"

    echo "Creating zip for submission: $ZIP_PATH"
    ditto -c -k --keepParent "$APP_PATH" "$ZIP_PATH"

    echo "Submitting to Apple notarization service..."
    xcrun notarytool submit "$ZIP_PATH" \
        --keychain-profile "$APPLE_NOTARIZE_KEYCHAIN_PROFILE" \
        --wait

    if [[ -d "$APP_PATH" && "$APP_PATH" == *.app ]]; then
        echo "Stapling notarization ticket..."
        xcrun stapler staple "$APP_PATH"
        xcrun stapler validate "$APP_PATH"
    else
        echo "Skipping stapling (only .app bundles support stapled notarization tickets; tickets for plain directories and standalone executables are checked online by CDHash)."
    fi

    echo ""
    echo "=== Notarization Complete ==="
fi

echo ""
echo "Done!"
