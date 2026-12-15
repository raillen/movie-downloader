#!/usr/bin/env bash
# Instala o Saimo TV Downloader mais recente a partir dos releases do GitHub.
set -euo pipefail

REPO="raillen/movie-downloader"
URL="https://github.com/${REPO}/releases/latest/download/saimotv-downloader-linux-x86_64.tar.gz"
BIN_DIR="${HOME}/.local/bin"
APP_DIR="${HOME}/.local/share/applications"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "${TMP_DIR}"' EXIT

echo "Baixando ${URL}..."
curl -fsSL "${URL}" -o "${TMP_DIR}/app.tar.gz"
tar -xzf "${TMP_DIR}/app.tar.gz" -C "${TMP_DIR}"

mkdir -p "${BIN_DIR}" "${APP_DIR}"
install -m755 "${TMP_DIR}/saimotv-downloader" "${BIN_DIR}/saimotv-downloader"

cat > "${APP_DIR}/saimotv-downloader.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Saimo TV Downloader
Exec=${BIN_DIR}/saimotv-downloader
Terminal=false
Categories=AudioVideo;
EOF
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "${APP_DIR}" >/dev/null 2>&1 || true
fi

echo "Instalado em ${BIN_DIR}/saimotv-downloader"
case ":${PATH}:" in
    *":${BIN_DIR}:"*) ;;
    *) echo "Aviso: adicione ${BIN_DIR} ao seu PATH." ;;
esac
if [ "$(ldconfig -p 2>/dev/null | grep -c 'libgtk-3\.so\.0')" -eq 0 ] || [ "$(ldconfig -p 2>/dev/null | grep -c 'libcurl\.so\.4')" -eq 0 ]; then
    echo "Aviso: instale as dependências: sudo apt install libgtk-3-0 libcurl4"
fi
