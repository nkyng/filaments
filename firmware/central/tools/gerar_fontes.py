#!/usr/bin/env python3
"""Converte a fonte Mont (Tridimenta) para fontes suaves do TFT_eSPI (formato .vlw).

Gera src/fontes_mont/mont.h. Essa pasta fica FORA do Git: a Mont é paga e o
repositório é público. Sem ela, o firmware usa as fontes padrão da tela.

Uso (no Mac, com a pasta do Google Drive sincronizada):
    ~/.esptool-venv/bin/python tools/gerar_fontes.py
    ~/.esptool-venv/bin/python tools/gerar_fontes.py --fontes "/outra/pasta/fonts"

Precisa de: pip install freetype-py
"""
import argparse
import glob
import os
import struct
import sys

import freetype

AQUI = os.path.dirname(os.path.abspath(__file__))
SAIDA = os.path.join(AQUI, "..", "src", "fontes_mont")
_achadas = glob.glob(os.path.expanduser(
    "~/Library/CloudStorage/GoogleDrive-*/Meu Drive/Tridimenta/Design System/fonts"))
DRIVE = _achadas[0] if _achadas else ""

TEXTO = [chr(c) for c in range(0x21, 0x7F)] + list("ÁÀÂÃÇÉÊÍÓÔÕÚÜáàâãçéêíóôõúü·…–°")
NUMEROS = list("0123456789-g")

# nome no firmware, arquivo, tamanho em px, caracteres
FONTES = [
    ("MONT_OVERLINE", "Mont-SemiBold.otf", 12, TEXTO),
    ("MONT_BODY", "Mont-Regular.otf", 15, TEXTO),
    ("MONT_LABEL", "Mont-SemiBold.otf", 15, TEXTO),
    ("MONT_TITLE", "Mont-Bold.otf", 19, TEXTO),
    ("MONT_VALUE", "Mont-Bold.otf", 28, TEXTO),
    ("MONT_BIG", "Mont-Heavy.otf", 58, NUMEROS),
]


def vlw(caminho, px, chars):
    face = freetype.Face(caminho)
    face.set_pixel_sizes(0, px)
    glifos = []
    for ch in sorted(set(chars), key=ord):
        if face.get_char_index(ch) == 0:
            continue
        face.load_char(ch, freetype.FT_LOAD_RENDER | freetype.FT_LOAD_TARGET_LIGHT)
        g = face.glyph
        bm = g.bitmap
        w, h = bm.width, bm.rows
        dados = bytearray()
        for r in range(h):
            dados += bytes(bm.buffer[r * bm.pitch:r * bm.pitch + w])
        avanco = (g.advance.x + 32) >> 6
        glifos.append((ord(ch), h, w, avanco, g.bitmap_top, g.bitmap_left, bytes(dados)))
    sobe = max(t for _, _, _, _, t, _, _ in glifos)
    desce = max((h - t) for c, h, _, _, t, _, _ in glifos if chr(c) in "gjpqy,") if any(
        chr(c) in "gjpqy," for c, *_ in glifos) else 0
    out = bytearray(struct.pack(">6i", len(glifos), 11, px, 0, sobe, desce))
    for c, h, w, a, t, l, _ in glifos:
        out += struct.pack(">7i", c, h, w, a, t, l, 0)
    for *_, dados in glifos:
        out += dados
    nome = os.path.basename(caminho).encode()
    out += bytes([len(nome)]) + nome + b"\0" + bytes([len(nome)]) + nome + b"\0" + b"\1"
    ref = "H" if any(c == ord("H") for c, *_ in glifos) else "0"
    altura = next(t for c, _, _, _, t, _, _ in glifos if c == ord(ref))
    return bytes(out), altura


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fontes", default=DRIVE, help="pasta com os .otf da Mont")
    a = ap.parse_args()
    os.makedirs(SAIDA, exist_ok=True)
    linhas = [
        "// Gerado por tools/gerar_fontes.py a partir da Mont. NAO vai para o Git (fonte paga).",
        "#pragma once",
        "#include <pgmspace.h>",
        "",
    ]
    total = 0
    alturas = []
    for nome, arq, px, chars in FONTES:
        caminho = os.path.join(a.fontes, arq)
        if not os.path.exists(caminho):
            sys.exit(f"Nao achei {caminho}")
        dados, altura = vlw(caminho, px, chars)
        alturas.append(str(altura))
        total += len(dados)
        linhas.append(f"// {arq} {px}px, {len(dados)} bytes")
        linhas.append(f"const uint8_t {nome}[] PROGMEM = {{")
        for i in range(0, len(dados), 24):
            linhas.append("  " + ",".join(f"0x{b:02X}" for b in dados[i:i + 24]) + ",")
        linhas.append("};")
        linhas.append("")
        print(f"{nome:14s} {arq:18s} {px:3d}px {len(dados):7d} bytes")
    linhas.append("// altura das maiusculas (px), na mesma ordem: para centralizar texto")
    linhas.append("const uint8_t MONT_CAP[] = {" + ", ".join(alturas) + "};")
    linhas.append("")
    with open(os.path.join(SAIDA, "mont.h"), "w") as f:
        f.write("\n".join(linhas))
    print(f"total {total} bytes -> src/fontes_mont/mont.h")


if __name__ == "__main__":
    main()
