# 4. Home Assistant: descontar o consumo da H2S e da U1 no Spoolman

Ao terminar uma impressão na **H2S**, o Home Assistant desconta do Spoolman o peso gasto em
cada slot. O rolo certo é achado pelo campo **Local** (`H2S AMS A1`…`A4`, `H2S Externo`), que a
central grava em **Colocar em**.

- Impressão concluída: desconta o peso que o fatiador calculou.
- Impressão que falhou ou foi cancelada: desconta proporcional ao progresso (ex.: 21% → 21% do peso).
- Para cada slot aparece uma notificação no Home Assistant, inclusive quando não há rolo naquele local.

Arquivos (pasta `packages` do Home Assistant):

- [`spoolman_h2s.yaml`](../servidor/home-assistant/packages/spoolman_h2s.yaml) — H2S (AMS 2 Pro e externo)
- [`spoolman_u1.yaml`](../servidor/home-assistant/packages/spoolman_u1.yaml) — U1 (`U1 T1`…`T4`). Usa os comandos do Spoolman do arquivo da H2S: instale os dois.

### U1 (Snapmaker, Moonraker em `192.168.31.163:7125`)

Não muda nada na impressora. No fim da impressão o Home Assistant lê do Moonraker:

- `/server/history/list` → `filament_weight` (gramas por filamento do fatiador) e, se cancelou, a fração impressa;
- `print_task_config.extruder_map_table` → em qual cabeça (T1–T4) cada filamento entrou.

Dispara por `sensor.snapmaker_u1_current_print_state` (`printing`/`paused` → `complete`/`cancelled`/`error`).

## Instalar (uma vez)

1. Instale o complemento **File editor** (Configurações → Complementos → Loja), se ainda não tiver.
2. No File editor, abra `configuration.yaml` e acrescente:

   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```

   Se já existir uma linha `homeassistant:`, acrescente só a linha `packages:` embaixo dela.
3. Crie a pasta **`packages`** (ao lado do `configuration.yaml`) e, dentro dela, os arquivos
   **`spoolman_h2s.yaml`** e **`spoolman_u1.yaml`**. Cole o conteúdo dos arquivos do repositório.
4. **Ferramentas de desenvolvedor → YAML → Verificar configuração**. Se estiver ok, **Reiniciar**.

## Testar

**Ferramentas de desenvolvedor → Ações** → `rest_command.spoolman_rolos_no_local`, com:

```yaml
local: H2S AMS A2
```

Toque em **Executar ação**. A resposta mostra o rolo que está nesse local (ou `[]` se não houver).

## Sensores da H2S (integração Bambu Lab, ha-bambulab)

| Sensor | Para quê |
|---|---|
| `sensor.escritorio_yann_h2s_print_status` | dispara em `running`/`pause` → `finish`/`failed` |
| `sensor.escritorio_yann_h2s_print_weight` | peso por filamento (`AMS 1 Tray N`) |
| `sensor.escritorio_yann_h2s_task_name` | `ams_mapping`: filamento → slot físico |
| `sensor.escritorio_yann_h2s_print_progress` | % para impressão que falhou |

A bobina das Bambu de terceiros mostra `remain: -1` (sem RFID Bambu), por isso o consumo vem do
peso calculado pelo fatiador e não do sensor de cada bandeja.
