# Changelog

Formato baseado em [Keep a Changelog](https://keepachangelog.com/pt-BR/1.1.0/) e [Versionamento Semântico](https://semver.org/lang/pt-BR/).

## 2.3.1

- O painel QCY mostra a carga dos fones esquerdo e direito.
- O perfil Baseus exibe o espectro de áudio e reúne ajustes de LDAC, modo jogo, áudio espacial e gestos. A bateria do estojo aparece no rodapé.

## 2.3.0 — BudPanel

- Identidade BudPanel no painel e no instalador.
- Seleção de perfil QCY ou Baseus, com suporte experimental ao Bass EP10 Pro.
- Ícones vetoriais, fonte Geist e indicadores de bateria lado a lado.

## [2.2.2] - 2026-11-29

- Instalador gráfico para Windows x64 com seleção de pasta e atalhos no menu Iniciar e na área de trabalho.
- Aba Atalhos para configurar comandos globais de controle de ruído e codec.
- Card com o ícone e o nome do modo ao usar um atalho. Na bandeja, a prévia de bateria mostra os dois fones após um segundo de espera.

## [2.2.1] - 2026-11-28 — estável

Revisão visual do painel. Nada mudou na troca de codec, no LDAC nem nos ajustes dos fones.

### Alterado
- **Fundo fosco (acrílico)**, desfocado como o painel de configurações rápidas do Windows; cartões, bordas e botões translúcidos por cima.
- **Abertura e fechamento sem piscar:** o painel é desenhado inteiro antes de subir de trás da barra de tarefas, e cada quadro acompanha a atualização da tela (60, 120 ou 144 Hz).
- **Bateria no topo,** ao lado do nome: pequena e em cinza, vermelha com 20% ou menos, verde com um raio carregando.
- **Cabeçalho mais compacto;** na aba Geral o espectro ocupa o espaço até o rodapé.
- **Ícones:**
  - nos modos (Cancelamento, Transparente, Normal) e nas cenas do controle de ruído (Adaptativo, Interior, Viagens, Barulho, Vento);
  - revistos em Espectro, Controle de ruído, Detecção de uso (orelha), Bass pesado (caixa de som) e Suave (folha).
- Destaque ao passar o mouse mais visível.

### Corrigido
- O modo de demonstração das capturas (`--show <página> demo`) não fica mais valendo nas aberturas seguintes; o painel sempre mostra a bateria real.

## [2.2.0] - 2026-11-28 — estável

Primeira versão pública do **qcydesktop**.

### Adicionado
- **Painel na bandeja (`qcytray`)** com Direct2D/DirectWrite:
  - estilo Windows 11, tema claro/escuro e o amarelo da QCY;
  - abas Geral e Som com transição animada;
  - bolinha de estado (conectado, procurando, aplicando, erro);
  - bateria no estilo iOS por fone.
- **Troca de codec sem UAC** por tarefas agendadas:
  - AAC (padrão), SBC e LDAC;
  - mostra a frequência em uso e o selo Hi-Res quando o LDAC toca a 88,2/96 kHz.
- **LDAC em modo usuário (`ldacsvc-bt`):**
  - BTstack sobre WinUSB, com o firmware Intel TLV;
  - 96 kHz / 24 bits com ABR;
  - qualidade Automática/990/660/330;
  - funciona com o Secure Boot ligado.
- **Ajustes dos fones por BLE**, como no app QCY:
  - efeitos sonoros e equalizador de 10 faixas;
  - controle de ruído com cenas e intensidade;
  - transparência com nível e aprimoramento vocal;
  - equilíbrio, modo jogo e detecção de uso;
  - também no modo LDAC, pelo próprio serviço.
- **Espectro ao vivo** do que está tocando, com os limites de cada codec.
- **Volume no LDAC:**
  - o volume do Windows é aplicado no áudio;
  - o AVRCP põe o volume interno dos fones no máximo;
  - o FxSound vira a saída padrão e aparece como "QCY MeloBuds Pro · LDAC".
- **Conexão dupla:** o LDAC a desliga (exigência do firmware), e ela é restaurada ao sair do LDAC se estava ligada.
- **Instalador e desinstalador** (`Instalar.cmd` / `Desinstalar.cmd`):
  - conferem a máquina;
  - registram o pacote WinUSB e o driver Intel da máquina;
  - cuidam do offload Intel;
  - criam as tarefas e a inicialização com o Windows.
- **Detecção automática dos fones** pareados (nenhum endereço fixo no código).
- **Ícone próprio** (`make-icon.ps1`) e versão nos programas (`VERSION`, `version.h`).

### Estabilidade
- **Troca de rádio:**
  - espera mínima de 15 s entre trocas;
  - só troca com o rádio iniciado;
  - limite de 20 s para a troca de driver;
  - os serviços de áudio e os seus dependentes são pausados e voltam sempre.
- **Sessão BLE:**
  - fica aberta entre ajustes;
  - os cliques vão para uma fila, sem perder nenhum;
  - o painel mostra a mudança na hora;
  - só o que mudou é lido de volta.
- **Serviço LDAC:**
  - aceita a conexão iniciada pelos fones;
  - um servidor ATT vazio responde à troca de MTU dos fones;
  - o encerramento por tarefa derruba o serviço junto (job object).

### Antes da 2.2.0
Desenvolvimento não publicado sobre o [LDAC A2DP for Windows](https://github.com/yariktop133/ldac-a2dp-windows): a rota com driver de kernel (descartada por exigir assinatura com o Secure Boot ligado) e a rota em modo usuário. Ver [FORK.md](FORK.md).

[2.2.2]: https://github.com/pfeihmartins/qcydesktop/releases/tag/v2.2.2
[2.2.1]: https://github.com/pfeihmartins/qcydesktop/releases/tag/v2.2.1
[2.2.0]: https://github.com/pfeihmartins/qcydesktop/releases/tag/v2.2.0
