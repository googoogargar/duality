#!/bin/sh
# Download the Unicode data files needed by unicode_gen.
# Usage: unicode_download.sh [output-directory] [unicode-version]
set -e

version="${2:-17.0.0}"
url="https://www.unicode.org/Public"
outdir="${1:-unicode}"

files="CaseFolding.txt DerivedNormalizationProps.txt PropList.txt \
SpecialCasing.txt CompositionExclusions.txt ScriptExtensions.txt \
UnicodeData.txt DerivedCoreProperties.txt NormalizationTest.txt Scripts.txt \
PropertyValueAliases.txt"

mkdir -p "$outdir"

for f in $files; do
    wget -q "${url}/${version}/ucd/${f}" -O "$outdir/$f"
done

wget -q "${url}/${version}/ucd/emoji/emoji-data.txt" -O "$outdir/emoji-data.txt"

wget -q "${url}/${version}/emoji/emoji-sequences.txt" -O "$outdir/emoji-sequences.txt"
wget -q "${url}/${version}/emoji/emoji-zwj-sequences.txt" -O "$outdir/emoji-zwj-sequences.txt"

echo "Unicode ${version} data downloaded to $outdir"
