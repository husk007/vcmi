#!/usr/bin/env bash
set -euo pipefail

# Probe a dependency that failed during AGP classpath resolution before building C++.
artifact=org/apache/httpcomponents/httpclient/4.5.14/httpclient-4.5.14.pom
probe() {
    local status
    if ! status=$(curl --silent --show-error --connect-timeout 10 --max-time 25 \
        --output /dev/null --write-out '%{http_code}' "$1/$artifact"); then
        status=000
    fi
    printf '%s' "$status"
}

primary=$(probe https://repo.maven.apache.org/maven2)
if [[ "$primary" == 200 ]]; then
    exit 0
fi
alternate=$(probe https://repo1.maven.org/maven2)
if [[ "$alternate" == 200 ]]; then
    echo "::notice::Using official Maven Central alternate endpoint (primary HTTP $primary)"
    echo 'VCMI_LAN_ACCEPTANCE_MAVEN_REPO1=true' >> "$GITHUB_ENV"
elif [[ "${1:-}" == true ]]; then
    echo "::warning::Maven Central probes failed ($primary/$alternate); trying restored Gradle cache"
else
    echo "::error::Maven Central unavailable ($primary/$alternate) with no exact Gradle cache hit; skipping native compilation"
    exit 1
fi
