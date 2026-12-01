# Baseus Bass EP10 Pro no Windows

O perfil público do EP10 Pro associa este modelo à família BP1, por Bluetooth LE. A tabela registra comandos de aplicação descritos para a família e as limitações do perfil específico. A troca no fone físico ainda precisa de validação. O perfil QCY usa outro serviço e outros comandos.

## Rotas de controle

Os números da tabela estão em hexadecimal. O aplicativo escreve quadros com prefixo BA. O fone notifica com prefixo AA. Quando há consulta de estado, uma resposta à escrita sozinha não confirma a alteração.

| Função | Consulta / escrita | Aplicação no painel |
|---|---|---|
| Controle de ruído | 33 / 34 | Implementado. Normal, ANC e transparência. A página **Ajustar ANC** envia os parâmetros adaptativo (68), interior (66), exterior (67), transporte (65) ou intensidade manual (01 a 05). A seleção acompanha o modo e o parâmetro devolvidos por 33. |
| Bateria | 02 para fones, 27 para estojo | Candidato a leitura. Validar os campos esquerdo/direito, porcentagem zero e disponibilidade de 27 antes de exibir o estojo. |
| Baixa latência | 23 / 24 | Candidato a alternador de modo jogo com releitura de 23. |
| Reforço de graves | 53 / 54 | O perfil prevê desligado ou ligado (00/01). |
| Áudio espacial | 42 / 43 | O estado 42 identifica desligado, música, cinema ou jogo. O opcode 43 também aparece em rotas de EQ. Usar o contrato e o estado da função selecionada. |
| Redução de vento | 51 / 52 | Exibir após resposta válida a 51. O último byte indica o estado. |
| LDAC no fone | 74 / 75 | Exibir após resposta válida a 74. Habilitar o recurso no fone e negociar o codec do áudio no Windows são operações distintas. |
| Gestos de toque | 21 / 22 | Perfil legado com configuração por gesto, lado e função permitida. Validar a identificação do protocolo antes de escrever. |
| Localizar fones | escrita 10 | Seleção de lado esquerdo, direito ou ambos e início/parada do som. Validar a parada antes de disponibilizar o botão de emissão. |

## Lacunas do modelo

O app Android possui uma tela de equalização, mas o perfil público ainda carece da tabela de presets específica do EP10 Pro. EQ personalizado, detecção de uso e configuração de multiponto também carecem de um contrato confirmado neste perfil. O conjunto de controles dos MeloBuds não determina o que o Baseus aceita.

## Fontes

- [Ficha do EP10 Pro na Baseus](https://eu.baseus.com/products/bass-ep10-pro-in-ear-tws-earbuds)
- [Perfil específico do EP10 Pro com a origem das evidências no APK](https://github.com/hoan02/b4s/blob/8fd9ff989bcfdeeb54f0bef070475ab3dcbfe132/src-tauri/catalog/models/bass-ep10-pro.json)
- [Codificação de comandos do B4S](https://github.com/hoan02/b4s/blob/8fd9ff989bcfdeeb54f0bef070475ab3dcbfe132/src-tauri/src/protocol/mod.rs)
- [Decodificação de notificações da família BP1](https://github.com/hoan02/b4s/blob/8fd9ff989bcfdeeb54f0bef070475ab3dcbfe132/src-tauri/src/protocol/families/bp1.rs)
