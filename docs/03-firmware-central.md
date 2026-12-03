# 3. Firmware da central (Wi-Fi + Spoolman)

Substitui o firmware de teste. A central passa a:

- mostrar o peso na balança;
- ler a tag do rolo e buscar o rolo no **Spoolman**;
- criar o rolo no Spoolman (tag nova) e gravar a tag no formato OpenSpool;
- salvar o peso restante (peso da balança − carretel vazio);
- registrar em qual impressora/slot o rolo foi colocado (campo **Local** do Spoolman).

## Antes: Spoolman pronto

1. Spoolman rodando e abrindo em `http://192.168.31.87:7912` (complemento **sem** Ingress).
2. Em **Filamentos**, cadastre os filamentos que você usa. Para cada um, preencha:
   - **Fabricante**, **Material** (PLA, PETG…), **Cor**;
   - **Peso** = filamento líquido do rolo (ex.: 1000 g). **Sem esse campo o Spoolman não aceita o peso restante.**
   - **Peso do carretel** = carretel vazio (ex.: Bambu ≈ 250 g). É o que a balança desconta.
     Dá para pesar pela própria central: **Ajustes → Pesar carretel vazio**.
     Também dá para preencher isso no **Fabricante** (peso do carretel vazio) e valer para todos os filamentos dele.

## Gravar

Igual ao teste (passo 4 do guia 1), com o arquivo
**`firmware/central/bin/central-cyd.bin`** (ou `central-cyd-st7789.bin`, se o teste usou esse).

> A gravação apaga a calibração. Depois, calibre de novo em **Ajustes → Calibrar balança**.

## Primeira vez: Wi-Fi

1. Ao ligar, a central tenta o Wi-Fi. Na primeira vez ela cria a rede **`Central-NFC`**.
2. No celular, conecte nessa rede. Abre uma página sozinha (se não abrir: `192.168.4.1`).
3. **Configure WiFi** → escolha a sua rede, digite a senha.
   O campo **Endereço do Spoolman** já vem com `http://192.168.31.87:7912`.
4. **Save**. A central conecta e as bolinhas **WiFi** e **Spoolman** no topo ficam verdes.

Para trocar depois: **Ajustes → Wi-Fi e endereço do Spoolman**.

## Uso

| Situação | O que fazer |
|---|---|
| **Rolo novo** (tag vazia) | Ponha o rolo na balança e encoste a tag → escolha **marca → linha → cor** (etapas com uma opção só são puladas) → **Criar rolo** (deixe a tag encostada). A central cria o rolo no Spoolman e grava a tag. |
| **Rolo conhecido** | Encoste a tag → aparece o rolo, o peso de agora e o que o Spoolman tem. |
| Atualizar o peso | **Salvar peso** (com o rolo na balança). |
| Colocar numa impressora | **Colocar em** → U1 1–4, AMS A1–A4, H2S externo ou Estoque. O rolo que estava nesse slot vai para **Estoque**. Se o rolo estiver na balança, o peso é salvo junto. |
| **Pesar carretel vazio** | **Ajustes → Pesar carretel vazio** → escolha o filamento → ponha o carretel vazio na balança → **Salvar** (só esse filamento) ou **Marca toda** (vale para os filamentos da marca sem peso próprio). Os rolos que tinham o peso antigo (ou nenhum) são atualizados juntos. |

No Spoolman, o **nome** do filamento começa pela linha: `Premium Preto Eclipse`, `Velvet Azul`, `Silk Cobre Elemento`. A central usa a 1ª palavra como linha e o resto como cor.

A tag recebe `{"protocol":"openspool", "type", "color_hex", "brand", "spool_id"}` — a U1 (Bespok3d)
lê o tipo e a cor; o `spool_id` liga a tag ao rolo do Spoolman.

O Spoolman ganha o campo extra **Tag NFC** (criado sozinho) com o UID da tag.

## Visual (Tridimenta)

Telas no tema **Grafite** do Design System da Tridimenta: fundo grafite, botão principal em
coral e o degradê Molten só no símbolo "T". Fonte **Mont**.

A Mont é paga e este repositório é público, então ela **não vai para o Git**:

1. `~/.esptool-venv/bin/python firmware/central/tools/gerar_fontes.py` — converte a Mont da
   pasta do Google Drive para `firmware/central/src/fontes_mont/` (ignorada pelo Git).
2. `firmware/central/tools/gerar_bin.sh` — gera:
   - `bin/central-cyd.bin` e `bin/central-cyd-st7789.bin`: **sem** a Mont (fonte padrão da tela), vão para o Git;
   - `bin/central-cyd-mont.bin` (completo) e `bin/central-cyd-mont-app.bin` (só o programa): **com** a Mont, ficam só no Mac.

Gravar só o programa mantém a calibração e o Wi-Fi:
`~/.esptool-venv/bin/python -m esptool --chip esp32 --baud 460800 write_flash 0x10000 firmware/central/bin/central-cyd-mont-app.bin`

## Locais usados

`U1 T1`…`U1 T4`, `H2S AMS A1`…`H2S AMS A4`, `H2S Externo`, `Estoque`.
A automação do Home Assistant usa esses nomes para descontar o consumo da H2S do rolo certo.
