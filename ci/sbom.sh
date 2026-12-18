#!/bin/bash
# CycloneDX 1.6 SBOMs for dovecot-s3box, written from what the build knows
# rather than scanned for: the modules and programs are meta, with the meta
# runtime linked in; s3box-migrate is built by meta-db-migrate; all of it is
# built for one Dovecot; the image is Ubuntu's packages, that Dovecot built
# from source, and the release.
#
#   ci/sbom.sh release <version> <dir> > release.cdx.json
#       the files of the release tarball in <dir>, by their hashes, the meta
#       runtime and meta-db-migrate inside them, and the Dovecot they are built
#       for (scope "excluded": the image, or you, provide it)
#
#   ci/sbom.sh image <release.cdx.json> <image-ref> <local-image> > image.cdx.json
#       the release, Dovecot as the image has it, the Ubuntu packages
#       installed (dpkg in the image) and the base image, by digest
#
# Needs jq and, for image, docker. Reads ci/meta-image, ci/dbm.sh
# (VERSION, SHA256, URL) and the Dockerfile (DOVECOT_VERSION, UBUNTU).
set -euo pipefail

here=$(cd "$(dirname "$0")/.." && pwd)
dbm_var() { sed -n "s/^$1=//p" "$here/ci/dbm.sh" | head -1; }
docker_arg() { sed -n "s/^ARG $1=//p" "$here/Dockerfile" | head -1; }
dovecot_v=$(docker_arg DOVECOT_VERSION)

document() { # <metadata-component-json> <components-json-array>
  jq -n --argjson app "$1" --argjson comps "$2" --arg ts "$(date -u +%Y-%m-%dT%H:%M:%SZ)" \
        --arg serial "urn:uuid:$(cat /proc/sys/kernel/random/uuid)" '
    {bomFormat: "CycloneDX", specVersion: "1.6", serialNumber: $serial, version: 1,
     metadata: {timestamp: $ts,
                tools: {components: [{type: "application", name: "dovecot-s3box ci/sbom.sh"}]},
                component: $app},
     components: $comps,
     dependencies: [{ref: $app["bom-ref"], dependsOn: [$comps[]["bom-ref"]]}]}'
}

dovecot() { # <scope> <description>
  jq -n --arg v "$dovecot_v" --arg s "$1" --arg d "$2" '
    {type: "application", "bom-ref": ("pkg:github/dovecot/core@" + $v), name: "dovecot",
     version: $v, purl: ("pkg:github/dovecot/core@" + $v), scope: $s, description: $d,
     licenses: [{expression: "LGPL-2.1-only AND MIT"}],
     externalReferences: [{type: "vcs", url: "https://github.com/dovecot/core"}]}'
}

case "${1:-}" in
release)
  version=${2:?version} dir=${3:?directory of the release}
  comps=()

  # the files shipped, by their hashes
  while read -r f; do
    comps+=("$(jq -n --arg f "$f" --arg h "$(sha256sum "$dir/$f" | cut -d' ' -f1)" '
      {type: "file", "bom-ref": ("file:" + $f), name: $f, hashes: [{alg: "SHA-256", content: $h}]}')")
  done < <(cd "$dir" && find . -type f \( -name '*.so' -o -name 's3box-*' \) | sed 's|^\./||' | sort)

  # the meta runtime, linked into every one of them
  meta_ref=$(cat "$here/ci/meta-image")
  comps+=("$(jq -n --arg ref "$meta_ref" '
    {type: "library", "bom-ref": "pkg:generic/meta-runtime", name: "meta-runtime",
     version: ($ref | split("@")[0] | split(":")[1] // "unknown"),
     properties: [{name: "meta:image", value: $ref}], licenses: [{license: {name: "proprietary (WizardTales)"}}],
     scope: "required",
     description: "runtime of metalang, the language dovecot-s3box is written in, linked statically",
     externalReferences: [{type: "distribution", url: "https://hub.docker.com/r/wxone/meta"}]}')")

  # meta-db-migrate, which s3box-migrate is built with and carries
  v=$(dbm_var VERSION)
  url=$(dbm_var URL | sed "s/\$VERSION/$v/g; s/\$NAME/$(dbm_var NAME | sed "s/\$VERSION/$v/g")/")
  comps+=("$(jq -n --arg v "$v" --arg h "$(dbm_var SHA256)" --arg u "$url" '
    {type: "library", "bom-ref": ("pkg:github/db-migrate/meta-db-migrate@" + $v), name: "meta-db-migrate",
     version: $v, purl: ("pkg:github/db-migrate/meta-db-migrate@" + $v), scope: "required",
     licenses: [{license: {id: "MIT"}}],
     hashes: [{alg: "SHA-256", content: $h}],
     description: "builds s3box-migrate and is linked into it",
     externalReferences: [{type: "distribution", url: $u}]}')")

  comps+=("$(dovecot excluded "the modules are built for exactly this Dovecot; the image builds it from source")")

  app=$(jq -n --arg v "$version" --arg c "$(git -C "$here" rev-parse HEAD 2>/dev/null || echo unknown)" '
    {type: "application", "bom-ref": ("pkg:github/wx-one/dovecot-s3box@" + $v), name: "dovecot-s3box",
     version: $v, purl: ("pkg:github/wx-one/dovecot-s3box@" + $v),
     licenses: [{license: {id: "EUPL-1.2"}}],
     externalReferences: [{type: "vcs", url: "https://github.com/wx-one/dovecot-s3box"}],
     properties: [{name: "git:commit", value: $c}]}')

  document "$app" "$(printf '%s\n' "${comps[@]}" | jq -s .)"
  ;;

image)
  release=${2:?release sbom} image=${3:?image ref} id=${4:?local image}
  comps=()

  comps+=("$(jq '.metadata.component + {components: [.components[] | select(.scope != "excluded")]}' "$release")")
  comps+=("$(dovecot required "built from source in the image, with the options of the Dockerfile")")

  # the Ubuntu packages installed, from dpkg in the image
  while read -r pkg ver src srcver arch; do
    case "$src" in
      glibc) l=LGPL-2.1-or-later ;;
      gcc-*) l="GPL-3.0-or-later WITH GCC-exception-3.1" ;;
      openssl) l=Apache-2.0 ;;
      zlib) l=Zlib ;;
      curl) l=curl ;;
      postgresql-*) l=PostgreSQL ;;
      tini) l=MIT ;;
      *) l="" ;;
    esac
    comps+=("$(jq -n --arg p "$pkg" --arg v "$ver" --arg s "${src:-$pkg}" --arg sv "${srcver:-$ver}" \
                     --arg a "$arch" --arg l "$l" '
      {type: "library", "bom-ref": ("pkg:deb/ubuntu/" + $p + "@" + $v), name: $p, version: $v,
       purl: ("pkg:deb/ubuntu/" + $p + "@" + $v + "?arch=" + $a + "&distro=ubuntu-24.04"),
       description: ("Ubuntu 24.04 package (source package " + $s + " " + $sv + ")")}
      + (if $l == "" then {} elif ($l | test(" WITH | OR ")) then {licenses: [{expression: $l}]} else {licenses: [{license: {id: $l}}]} end)')")
  done < <(docker run --rm --entrypoint dpkg-query "$id" -W \
             -f '${Package} ${Version} ${source:Package} ${source:Version} ${Architecture}\n')

  base=$(docker_arg UBUNTU)
  case "$base" in *@sha256:*) ;; *) echo "no UBUNTU by digest in the Dockerfile" >&2; exit 1 ;; esac
  comps+=("$(jq -n --arg s "$base" '
    {type: "container", "bom-ref": "base-image", name: ($s | split("@")[0]), version: ($s | split("@")[1]),
     description: "the base image, Ubuntu 24.04; its packages are listed above",
     externalReferences: [{type: "distribution", url: "https://hub.docker.com/_/ubuntu"}]}')")

  app=$(jq -n --arg i "$image" --arg v "$(jq -r .metadata.component.version "$release")" '
    {type: "container", "bom-ref": ("image:" + $i), name: $i, version: $v,
     licenses: [{expression: "EUPL-1.2 AND LGPL-2.1-only AND MIT"}]}')

  document "$app" "$(printf '%s\n' "${comps[@]}" | jq -s .)"
  ;;

*)
  sed -n '2,19p' "$0"; exit 2 ;;
esac
