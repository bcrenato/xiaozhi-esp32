#!/usr/bin/env python3
"""Junta o firmware (merged-binary.bin) e o assets.bin em UM arquivo para gravar de uma vez.

Uso:
    python juntar.py merged-binary.bin assets.bin completo.bin [offset_do_assets] [tamanho_da_particao]

O offset e o tamanho da particao "assets" estao no partitions/v2/16m.csv do firmware
(padrao: 0x800000 e 0x800000, ou seja, 8 MB a partir de 8 MB).
"""
import sys

if len(sys.argv) < 4:
    sys.exit(__doc__)

firmware, assets, saida = sys.argv[1:4]
offset = int(sys.argv[4], 0) if len(sys.argv) > 4 else 0x800000
part_size = int(sys.argv[5], 0) if len(sys.argv) > 5 else 0x800000

fw = open(firmware, "rb").read()
asset = open(assets, "rb").read()

if len(asset) > part_size:
    sys.exit(f"ERRO: o assets.bin tem {len(asset)} bytes e a particao so tem {part_size}.")

img = bytearray(fw)
if len(img) < offset + len(asset):
    img.extend(b"\xff" * (offset + len(asset) - len(img)))   # 0xFF = flash apagada
img[offset:offset + len(asset)] = asset                     # sobrescreve a regiao do assets

open(saida, "wb").write(img)
print(f"firmware:  {len(fw):>10} bytes ({len(fw) / 1048576:.2f} MB)")
print(f"assets:    {len(asset):>10} bytes, gravado em 0x{offset:X}")
print(f"completo:  {len(img):>10} bytes -> {saida}")
if len(fw) > offset:
    print("aviso: o firmware ja ocupava a regiao do assets (assets padrao); foi substituido.")
