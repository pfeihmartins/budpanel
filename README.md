<p align="center"><img src="docs/brand/banner.png" alt="BudPanel para Windows com controle de ruído, atalhos, bateria e equalizador" width="100%"></p>

# BudPanel

Controle os **QCY MeloBuds Pro** e **Baseus Bass EP10 Pro** pela bandeja do Windows 11. Escolha o modelo em Configurações para ver os controles disponíveis.

O perfil Baseus oferece controle de ruído experimental por Bluetooth LE. Os recursos de codec, equalização e LDAC descritos abaixo são do perfil QCY. [Detalhes do suporte Baseus](docs/baseus-ep10-pro.md)

Versão estável atual: **2.3.0** · [Releases](https://github.com/pfeihmartins/budpanel/releases) · [CHANGELOG](CHANGELOG.md) · Licença Apache-2.0 (com componentes de terceiros, ver [NOTICE](NOTICE))

---

## O que faz

- **Ícone na bandeja** (seta `^`): clique esquerdo abre o painel; clique direito abre o menu (Configurações / Sair).
- **Atalhos globais configuráveis** para alternar entre cancelamento, transparência e modo normal.
- **Bateria** de cada fone, com cor por nível, no estilo do iPhone.
- **Troca de codec com um clique, sem reiniciar:** AAC (padrão), SBC ou **LDAC até 96 kHz / 990 kbps**.
- **Ajustes dos fones, como no app QCY**:
  - efeitos sonoros (7 predefinidos + equalizador de 10 faixas);
  - controle de ruído com cenas e intensidade;
  - transparência com nível e aprimoramento vocal;
  - equilíbrio esquerdo/direito;
  - modo jogo e detecção de uso.
- Esses ajustes **funcionam também no modo LDAC**.
- **Espectro ao vivo** do que está tocando, comparado ao limite de frequência de cada codec.
- **Volume do Windows** funcionando em todos os modos.
- A saída de som aparece como "Fones de ouvido (QCY MeloBuds Pro · LDAC)" no modo LDAC.

## Requisitos

| | Necessário |
|---|---|
| Sistema | Windows 11 64 bits (testado no build 26300) |
| Fones | QCY MeloBuds Pro ou Baseus Bass EP10 Pro pareados no Windows |
| LDAC | Rádio Bluetooth **Intel AX201** (`USB\VID_8087&PID_0026`), presente em muitos notebooks Intel de 11ª/12ª geração |
| LDAC | **FxSound** instalado (gratuito): o LDAC toca pela saída virtual dele |

Em outro rádio Bluetooth, o LDAC não fica disponível. O painel, a bateria, os ajustes dos fones e o AAC/SBC funcionam normalmente.

## Instalar

1. Pareie os fones em **Configurações › Bluetooth**.
2. Baixe o [instalador para Windows x64](https://github.com/pfeihmartins/budpanel/releases/download/v2.3.0/BudPanel-2.3.0-Setup.exe) e abra o arquivo.
3. Aceite o pedido de administrador, escolha a pasta do painel e os atalhos que deseja criar e clique em **Instalar**.

Os componentes de Bluetooth ficam em `C:\Program Files\QCY MeloBuds` e os dados em `C:\ProgramData\LdacA2dp`. Para desinstalar, procure **BudPanel** em Aplicativos instalados do Windows.

O que o instalador muda no sistema:

- **Certificado:** confia no certificado público do pacote do rádio, "melobuds-ldac WinUSB (local, key destroyed)". A chave privada foi apagada logo depois de assinar, e o driver em si é o WinUSB da própria Microsoft.
- **Pacote do rádio:** registra esse pacote com `pnputil`. O rádio continua no driver da Intel até você escolher LDAC.
- **Offload Intel:** desliga o *offload* de áudio Bluetooth da Intel (`INTELAUDIO\…LINKTYPE_03`), se existir. O desinstalador religa.
- **Tarefas agendadas:** cria `\QCY MeloBuds\Codec AAC|SBC|LDAC`. Elas rodam como SISTEMA e podem ser iniciadas pelo usuário, e é isso que permite trocar o codec sem UAC.
- **Inicialização:** coloca o painel para abrir junto com o Windows (`HKCU\…\Run`).

## Usar

- **AAC é o modo padrão.** Escolha **LDAC** no painel quando quiser mais qualidade; a troca leva uns 5 s.
- **Bluetooth do Windows no LDAC:** o computador tem um rádio só, e no LDAC ele passa para o nosso serviço. O Bluetooth do Windows some até você voltar ao AAC. Mouse e teclado com receptor USB próprio não são afetados.
- **Celular no LDAC:** o firmware dos fones desliga a **conexão dupla** quando o LDAC deles é ligado, então o celular desconecta. O app guarda como ela estava e a religa ao sair do LDAC.
- **Ajustes pelo PC:** os fones aceitam **um app por vez** por BLE. Feche o app QCY no celular antes de ajustar pelo PC.
- **Estojo:** a carga do estojo não aparece porque esses fones não a informam (o campo vem sempre zerado).

## Como funciona

```
 qcytray.exe (usuário)            qcycodec.exe (SISTEMA, via tarefa agendada)
 ├─ painel Direct2D/DirectWrite   ├─ AAC/SBC: rádio no driver Intel + BluetoothAacEnable
 ├─ BLE dos fones (WinRT GATT)    └─ LDAC: troca o driver do rádio para WinUSB (DiInstallDevice,
 ├─ espectro (WASAPI loopback)         serviços de áudio pausados, limite de tempo) e roda:
 └─ saída padrão (IPolicyConfig)
                                   ldacsvc-bt.exe (SISTEMA)
                                   ├─ BTstack em modo usuário sobre WinUSB (firmware Intel TLV)
                                   ├─ chave de pareamento do Windows reaproveitada (BTHPORT\Keys)
                                   ├─ A2DP com endpoint LDAC (libldac + ABR), 96 kHz / 24 bits
                                   ├─ captura: loopback da saída FxSound → reamostragem → LDAC
                                   ├─ volume do Windows aplicado no áudio; AVRCP absolute volume = 127
                                   └─ BLE dos fones (GATT cliente + servidor ATT vazio) a pedido
                                      do painel (%ProgramData%\LdacA2dp\qcy-request.txt)
```

**Secure Boot ligado:** nenhum driver de kernel nosso é carregado. O rádio só troca entre o driver da Intel e o WinUSB da Microsoft (`winusb.inf`), e a pilha Bluetooth do modo LDAC roda em modo usuário.

### Protocolo BLE QCY (serviço `0xA001`)

- Escrita em `0x1001`; notificações em `0x1002`.
- Quadro: `FF <len> <cmd> <n> <dados…>`. Leitura: `FF 03 FE 01 <cmd>`.

| cmd | Função | Valores |
|---|---|---|
| 9 | Modo jogo | 1 liga, 2 desliga |
| 22 | Equilíbrio | 0–100 (50 = centro) |
| 23 | Controle de ruído | modo, cena, nível. 1 = cancelamento (cenas 5 adaptativo, 1 interior, 2 viagens, 3 barulho, 4 vento; nível 0–2). 3 = transparência (cena 1, nível 1–6; cena 2 = vocal). 2 = normal |
| 34 | Equalizador paramétrico | índice, ganho mestre, 20 faixas × (Hz u16, dB×100 s16, Q×100 u16, tipo) |
| 35 | LDAC nos fones | 1 liga, 2 desliga (os fones reiniciam e a conexão dupla desliga) |
| 36 | Conexão dupla | 1 liga, 2 desliga (os fones reiniciam e o LDAC desliga) |
| 44 | Detecção de uso | ativo, música, ANC |

A bateria vem do anúncio BLE (fabricante `0x521C`), nos bytes 5/6/7. O bit 7 indica que está carregando.

## Compilar

Pré-requisitos:

- Visual Studio 2022 ou Build Tools, com "Desenvolvimento para desktop com C++".
- Windows SDK 10.0.22621 ou mais novo.
- CMake e Ninja no PATH.
- Um checkout do [BTstack](https://github.com/bluekitchen/btstack). Foi testado no commit `9edb5d8`.

```powershell
git clone https://github.com/pfeihmartins/budpanel
cd budpanel
.\package\Build-All.ps1 -BtstackRoot C:\caminho\btstack   # compila e gera dist\budpanel-<versão>.zip
```

Antes do pacote, faltam duas coisas que não ficam no repositório:

- **Firmwares Intel:** coloque os `ibt-*.sfi`/`.ddc` e o `LICENCE.ibt_firmware` (do linux-firmware, pasta `intel/`) em `build\firmware`.
- **Pacote WinUSB assinado:** gere com `usermode\winusb-intel\sign-winusb-inf.ps1`. O `.cat` e o `.cer` são criados por máquina e não ficam no git.

| Pasta / arquivo | Conteúdo |
|---|---|
| `usermode/tray/` | `qcytray.cpp` (app), `panel.inc` (painel), `analyzer.inc` (espectro), `qcycodec.cpp` (troca de codec), `headphones.h`, `make-icon.ps1` |
| `service/` | `ldacsvc-bt`: sink BTstack, captura, codificadores, sessão |
| `usermode/winusb-intel/` | INF do WinUSB para o rádio e o script que assina |
| `usermode/btstack/` | configuração do BTstack e o carregador de firmware Intel TLV |
| `package/` | instalador, desinstalador, `Build-All.ps1`, `Build-Package.ps1` |
| `docs/brand/` | banner e ícone do projeto (`banner.html`: capturas do painel real (`panel-geral.png`, `panel-som.png`) com onda sonora e partículas animadas no GSAP; `?icon` gera o ícone e `?still` a versão parada para exportar) |
| `FORK.md` | histórico técnico desta derivação (rota em modo usuário, decisões e testes) |

## Solução de problemas

| Sintoma | O que fazer |
|---|---|
| "Pareie os QCY MeloBuds no Windows" | Pareie em Configurações › Bluetooth; o app detecta sozinho |
| "feche o app QCY no celular" | Os fones atendem um app por vez por BLE |
| LDAC não conecta | Fones fora do estojo e perto do PC. Veja `C:\ProgramData\LdacA2dp\logs\session-*.log` e `codec-mode.log` |
| Troca recusada / rádio preso | O app espera 15 s entre trocas e só troca com o rádio pronto. Se ainda assim o rádio travar, reinicie o Windows: ele volta ao AAC sozinho |
| Sem som no LDAC | Confira se o FxSound está instalado; a saída padrão deve ser "QCY MeloBuds Pro · LDAC" |

## Versões

O projeto segue o [Versionamento Semântico](https://semver.org/lang/pt-BR/):

- Cada versão tem uma tag `vX.Y.Z` e uma Release com o pacote `.zip` pronto.
- A versão atual está no arquivo `VERSION` e em `usermode/tray/version.h`.

O histórico está no [CHANGELOG](CHANGELOG.md).

## Créditos e licenças

- Baseado em [LDAC A2DP for Windows](https://github.com/yariktop133/ldac-a2dp-windows) (Apache-2.0).
- LDAC por [libldac](https://android.googlesource.com/platform/external/libldac) (Sony/AOSP, Apache-2.0).
- Pilha Bluetooth em modo usuário: [BTstack](https://github.com/bluekitchen/btstack) (BlueKitchen). A licença dele só permite uso pessoal e não comercial; ver `package/TERCEIROS.txt`.
- QCY, MeloBuds, LDAC, Hi-Res Audio e as demais marcas pertencem aos seus titulares. Este projeto não é afiliado a eles.
