# Central NFC de Filamentos

Estação de bancada para controlar os rolos de filamento das impressoras
**Snapmaker U1** e **Bambu Lab H2S (AMS 2 Pro)**.

Cada rolo recebe uma tag NFC (NTAG213, formato OpenSpool). A central lê a tag, pesa o rolo
e diz em qual impressora e slot ele está. O consumo de cada impressão é descontado no Spoolman.

## Hardware

| Peça | Função |
|---|---|
| ESP32-2432S028R ("CYD", tela 2,8") | cérebro + tela touch |
| PN532 (I2C) | lê e grava as tags NFC |
| HX711 + célula de carga 10 kg | balança |
| Tags NTAG213 | uma por rolo |

## Etapas

1. **[Teste do hardware](docs/01-teste-do-hardware.md)** — ligar tudo na bancada e conferir.
2. **[Impressão da caixa (v0)](docs/02-impressao-da-caixa.md)** — STL prontos com medidas padrão
3. **[Firmware da central](docs/03-firmware-central.md)** — telas, Wi-Fi, Spoolman, visual Tridimenta
4. **[Home Assistant: consumo da H2S](docs/04-home-assistant.md)** ← *agora*
5. U1: consumo via Bespok3d/Moonraker + Spoolman

## Estrutura

- `firmware/central/` — firmware da central (PlatformIO). Binários prontos em `bin/`.
- `firmware/teste-hardware/` — firmware de teste (não usar mais).
- `servidor/home-assistant/` — automações do Home Assistant.
- `docs/` — guias passo a passo.
- `hardware/` — caixa paramétrica (OpenSCAD) e STL prontos em `hardware/stl/`.
