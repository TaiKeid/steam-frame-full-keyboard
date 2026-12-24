# Full Keyboard for Steam Frame

<p align="center"><a href="README.md">English</a> | <a href="README.ja.md">日本語</a> | <a href="README.zh-Hans.md">简体中文</a> | <a href="README.ru.md">Русский</a> | <a href="README.es.md">Español</a> | <b>Português (Brasil)</b> | <a href="README.de.md">Deutsch</a> | <a href="README.fr.md">Français</a></p>

Uma alternativa em tamanho completo ao teclado virtual integrado do Steam Frame, feita para o uso diário no headset. Ela traz setas de verdade, teclado numérico, Ctrl e Alt, e teclas próprias para Recortar, Copiar e Colar, além de digitação por deslize, ditado e emojis, em 47 idiomas.

![Full Keyboard for Steam Frame](docs/images/keyboard-tilted.png)

## Instalação rápida

<p align="center"><a href="https://github.com/TaiKeid/steam-frame-full-keyboard/releases/latest/download/Full_Keyboard_installer-aarch64.AppImage"><img src="docs/images/install-button.pt-BR.svg" alt="Baixar o instalador do Full Keyboard"></a></p>
<p align="center"><sub>Este instalador é para o Steam Frame, não para PC.</sub></p>

1. Abra esta página no navegador do Steam Frame e baixe o instalador com o botão acima.
2. Abra a pasta onde ele foi salvo, normalmente **Downloads**, e clique duas vezes no instalador. O navegador não consegue abri-lo.
3. Quando perguntar se você quer abrir o arquivo, escolha sim, e quando perguntar se você confia nele, escolha sim também. Isso só acontece na primeira vez.
4. Siga os passos do instalador.

Para instalar pelo terminal, veja [Instalação manual](#instalação-manual).

## O que ele faz

- Layout em tamanho completo com F1–F12, teclas de navegação, setas, um teclado numérico que pode ser ocultado e teclas Shift, Ctrl e Alt que travam quando mantidas pressionadas.
- Teclas próprias de Recortar, Copiar e Colar que enviam Ctrl+X, Ctrl+C e Ctrl+V, ou as teclas próprias de um terminal, como Ctrl+Shift+C e Ctrl+Shift+V.
- Ditado: fale em vez de digitar, com reconhecimento no headset ou no seu próprio servidor de voz Whisper. Corrija o texto em um editor e envie, ou deixe **Digitar enquanto falo** (Type as I speak) digitar cada frase direto no app. Veja [ditado](#ditado).
- Digitação por deslize, desativada após uma instalação manual e à sua escolha no instalador, para inglês, alemão, francês, espanhol, italiano, português, polonês, holandês, sueco, ucraniano, russo, chinês pinyin e [mais 25 idiomas](docs/configuration.md#swipe-typing), do tcheco ao árabe e ao hebraico. A digitação por deslize usa a tecnologia "FUTO Swipe".
- Sugestões de digitação, ativadas por padrão, nos idiomas que têm digitação por deslize: até cinco formas de completar a palavra que você está digitando, com as que você mais usa primeiro.
- Conversão de japonês com o Mozc, com candidatos enquanto você digita, e um teclado flick japonês de 12 teclas no estilo dos celulares.
- **Puxar para Shift**, desativado após uma instalação manual e à sua escolha no instalador: puxe uma tecla para baixo para obter o caractere com Shift dela; por exemplo ^ na tecla 6, ou uma maiúscula enquanto a digitação por deslize está desativada.
- Um seletor de emojis com Recentes, Favoritos organizados arrastando, categorias e tons de pele.
- **Manter aberto sobre apps** (Stay open over apps): o teclado fica no lugar quando o painel fecha, para digitar em janelas flutuando no mundo; aponte para uma janela flutuante para clicar nela com o laser do SteamVR.
- **Modo de foco** (Focus mode): com a substituição nativa, o teclado continua aberto quando um campo de texto fecha, pronto para o próximo campo ou app, e avisa quando digitaria em uma janela que você não está vendo.
- **Suporte a streaming** (Streaming support): digita em jogos e apps que o Steam transmite do seu PC, com atalhos e qualquer tecla, e de um PC com Windows, texto em qualquer idioma. Veja [jogos por streaming](docs/streamed-games.md#through-steams-own-streaming-streaming-support).
- **Barra de atalhos** (Shortcut bar): seus próprios botões acima do teclado, agrupados em perfis. Um botão envia um atalho, executa uma macro de teclas e esperas, ou inicia um script ou comando no headset, e um perfil pode aparecer sozinho quando o aplicativo dele está em primeiro plano. Veja [a barra de atalhos](docs/shortcut-bar.md).
- Digitação com o laser do controle, com cliques hápticos e retorno ao passar o laser, além de sons de tecla opcionais com seis efeitos.
- Mova o teclado pela alça abaixo dele ou agarrando-o, redimensione-o por qualquer canto inferior, curve-o ao seu redor, fixe-o no lugar e deixe o nivelamento automático endireitá-lo depois de mover.
- Acompanhamento do painel, posição salva e recuperação abrindo o app de novo para recentralizar.
- Vinte e cinco temas, claros e escuros e um de alto contraste, escolhidos por uma prévia do teclado, com uma opção de Fundo transparente. Layouts, idiomas e temas são arquivos JSON editáveis, escolhidos em um menu de configurações dentro da RV.
- Substituição opcional do teclado nativo, início com o SteamOS e atualizações pelo app com reversão automática.
- Um protocolo de integração experimental que permite que shells alternativos do Steam Frame hospedem o teclado: abrindo, posicionando, estilizando e atualizando-o. Veja [integração com shells](docs/integration.md).
- Inglês, espanhol, chinês simplificado e tradicional, japonês, alemão, francês, português, coreano, árabe, italiano, hindi, russo, turco, indonésio, polonês, holandês, vietnamita, tailandês, ucraniano, sueco, finlandês, dinamarquês, norueguês, tcheco, húngaro, romeno, grego, eslovaco, hebraico, croata, esloveno, malaio, estoniano, letão, lituano, búlgaro, catalão, sérvio, persa, filipino, islandês, georgiano, armênio, cazaque, azerbaijano, macedônio e albanês, cada um no seu layout nacional padrão, com teclados regionais e alternativos para muitos deles. O chinês tem pinyin simplificado e tradicional, e o tradicional também tem zhuyin, cangjie e quick; o coreano usa hangul de dois conjuntos.

![Digitação por deslize, entrada em japonês, ditado, emojis e Configurações do Full Keyboard no Steam Frame](docs/images/full-keyboard-demo.webp)

*Digitação por deslize, entrada em japonês, ditado, o seletor de emojis e Configurações, gravados no Steam Frame com uma versão anterior do Full Keyboard.*

## Instala como usuário, sem passos extras

- **Sem sudo, acesso root ou senha de administrador.** O Full Keyboard é instalado na sua pasta pessoal, com o seu próprio usuário. Você nunca precisa definir uma senha no Frame nem ativar o Modo Desenvolvedor.
- **Uma instalação, depois atualizações de dentro do app.** Após a primeira instalação, as Configurações encontram novas versões e as instalam com um botão, e voltam para a versão anterior se uma nova não conseguir iniciar.
- **Simplesmente funciona.** A digitação funciona assim que ele é instalado, e **Substituir teclado nativo** também não precisa de configuração: usa uma conexão local que o SteamOS já oferece ao Steam em todo Frame.
- **Sobrevive a reinicializações e atualizações do SteamOS.** Com **Iniciar com o SteamOS** ativado, ele inicia oculto em segundo plano após cada inicialização. As atualizações do SteamOS não mexem na sua pasta pessoal, então o teclado e suas configurações continuam lá.
- **Não é invasivo.** Ele não altera nenhum arquivo, serviço do sistema ou permissão de dispositivo do Steam ou do SteamOS. A substituição intercepta o teclado do Steam só enquanto o Full Keyboard está em execução e, se ele parar, o teclado do próprio Steam volta sozinho. Com o Suporte a streaming ativado, uma configuração na sua própria pasta de configuração faz o início do Steam carregar a biblioteca dele, depois de uma verificação que deixa o Steam como está se a biblioteca falhar.
- **Uso de memória.** O headset carrega um modelo de voz por vez e o libera após cerca de 60 segundos sem reconhecimento local. A conversão de japonês e chinês só funciona enquanto o idioma está adicionado. Desativar a digitação por deslize libera o modelo correspondente. As sugestões liberam a lista de palavras após cinco minutos sem digitar e o seletor de emojis libera as imagens ao fechar. O teclado redesenha apenas as teclas que mudam e passa a quatro atualizações por segundo quando está oculto ou você tira o headset.
- **Nunca lê sua área de transferência.** Recortar, Copiar e Colar só pressionam seus atalhos, e o texto chega aos apps como texto. O Full Keyboard só escreve na área de transferência quando você escolhe Colar para o ditado ou para Unicode no KDE, e para digitar no Moonlight caracteres além do ASCII.

## Onde funciona

O Full Keyboard é feito para a **experiência no próprio dispositivo**: o painel do Frame, os campos de texto do Steam e os apps rodando no Frame, incluindo apps de desktop e janelas flutuando no mundo. Selecione um campo de texto e digite com o laser do controle.

**O Full Keyboard pode substituir o teclado nativo; o instalador pergunta se ele deve fazer isso.** Com **Substituir teclado nativo** (Replace native keyboard) ativado em Configurações → Integração, as solicitações de teclado compatíveis abrem o Full Keyboard enquanto ele está em execução. Não é preciso configurar nada: ela usa uma conexão local que o SteamOS já oferece ao Steam em todo Frame e volta ao teclado original se ela ficar indisponível. **Iniciar com o SteamOS** (Start with SteamOS), no mesmo cartão, o inicia em segundo plano ao entrar no sistema, oculto até ser chamado; o instalador o ativa junto com a substituição. Após uma instalação manual, ambos ficam desativados: o Full Keyboard é aberto manualmente e o botão de teclado do SteamOS abre o teclado original. Veja [substituição do teclado nativo](docs/native-replacement.md).

Normalmente o teclado vive no painel: fechar o painel oculta o teclado e libera sua entrada, e reabrir o traz de volta. Ative **Manter aberto sobre apps**, ao lado do alfinete, para mantê-lo no mundo depois que o painel fecha. Aponte qualquer um dos controles para uma tecla e puxe o gatilho; um ponto mostra para onde cada um está mirando. Com Substituir teclado nativo ativado, uma solicitação de teclado vinda de uma janela fixada no mundo abre o Full Keyboard ali mesmo.

Ele digita em apps rodando no Frame e em apps e jogos de PC transmitidos pelo Moonlight. Com **Suporte a streaming** (Streaming support) ativado em Configurações → Integração, ele também digita em jogos e apps que o próprio Steam transmite do seu PC: atalhos e qualquer tecla, e de um PC com Windows, texto em qualquer idioma. Ele precisa de Substituir teclado nativo e fica desativado até você ativá-lo ou responder Sim no instalador, instala uma biblioteca adicional sem alterar nenhum arquivo do Steam ou do SteamOS, e começa a funcionar depois de reiniciar o SteamOS uma vez ([jogos por streaming](docs/streamed-games.md)). Ele **não é um teclado para apps de RV transmitidos de um PC pelo Steam Link**.

Cada versão passa por conjuntos de testes automáticos no computador de desenvolvimento e no Frame, e seus recursos são verificados no headset no painel, nos campos de texto do Steam, em apps de desktop e em janelas flutuantes. Ainda assim, os apps podem diferir em como recebem o foco, em mapas de teclado fora do padrão americano e em métodos de entrada; veja [limitações conhecidas e solução de problemas](docs/runtime.md). Comentários de usuários fluentes em japonês, chinês e coreano são especialmente bem-vindos. Sem um Steam Frame, você pode experimentar o teclado em um PC com Linux no [simulador de desktop](docs/simulator.md).

## Instalação manual

O pacote da versão não precisa de ferramentas de IA, compilação, `sudo` nem acesso de escrita ao SteamOS.

1. No **Steam Frame**, abra a [página de versões no GitHub](https://github.com/TaiKeid/steam-frame-full-keyboard/releases) em um navegador. Baixe `framekeyboard-0.21.0-aarch64.tar.gz` e `SHA256SUMS` dos arquivos da versão para **Downloads**. Não baixe o arquivo de código-fonte gerado automaticamente pelo GitHub para esta instalação.
2. Abra um terminal no ambiente de desktop do Frame e execute:

   ```sh
   cd ~/Downloads
   sha256sum -c SHA256SUMS
   tar -xzf framekeyboard-0.21.0-aarch64.tar.gz
   cd framekeyboard-0.21.0-aarch64
   bash install.sh
   ```

   Continue somente se a soma de verificação informar `OK`. Para uma versão mais nova, use os nomes do arquivo e do diretório extraído dela.
3. Volte ao painel do Frame e abra o **Full Keyboard** pelo inicializador de apps. Você também pode abri-lo por um terminal:

   ```sh
   ~/.local/bin/framekeyboard
   ```

A instalação adiciona uma entrada de aplicativo de desktop chamada **Full Keyboard**. Se você também quiser um atalho na Biblioteca do Steam, use a opção **Adicionar um jogo não Steam** (Add a Non-Steam Game) do Steam e selecione o Full Keyboard. Um atalho criado manualmente tem um nome próprio; se precisar, renomeie um atalho antigo do FrameKeyboard nas Propriedades dele.

Tudo é instalado dentro do seu diretório pessoal. O `install.sh` preserva as configurações e os perfis personalizados, substitui a versão de produção atual e não ativa a inicialização automática nem altera arquivos do Steam. Instalações de desenvolvimento e diretórios de versões antigas sem marcação são preservados. Os nomes de arquivo e os comandos internos continuam sendo `framekeyboard`.

O teclado procura uma nova versão estável a cada poucas horas e coloca um ponto no botão de Configurações quando há uma. Para atualizar, abra as Configurações e pressione **Baixar e instalar atualização** no topo, ao centro, ou **Verificar atualizações** no mesmo lugar para verificar agora. O teclado verifica o arquivo, instala e reinicia, preservando suas configurações. A versão de produção anterior permanece até a nova confirmar que iniciou corretamente e então é removida. Uma falha ao iniciar é revertida automaticamente. Veja [atualizações](docs/updates.md).

Para desinstalar, execute `bash ~/.local/share/framekeyboard/current/uninstall.sh`. Ele encerra o teclado e seus processos auxiliares, remove o app, seu serviço de inicialização, a configuração do Suporte a streaming para o início do Steam, o inicializador, a entrada do menu, e as imagens dos temas e os nomes de apps que a barra de atalhos encontrou, que guarda na sua pasta de cache, e mantém suas configurações, os perfis da sua barra de atalhos e os scripts em `~/.config/framekeyboard/scripts/`, a menos que você adicione `--purge`, que apaga tudo isso. O teclado do Steam volta a ser usado. Veja [reversão e remoção](docs/runtime.md#update-rollback-and-removal). O botão **Desinstalar** do instalador faz o mesmo e pergunta se você quer mantê-los.

Para uma atualização manual, feche primeiro o Full Keyboard. Com a substituição nativa ativada, use Configurações → Sair do Full Keyboard. Baixe os arquivos da nova versão e repita os passos de instalação. O `install.sh` permite reinstalar a mesma versão ou instalar uma mais antiga, e se recusa a continuar enquanto o Full Keyboard está em execução. O instalador também atualiza, volta de versão ou reinstala, mantendo suas configurações, e antes fecha o Full Keyboard se estiver em execução. Reverter manualmente significa reinstalar o pacote de uma versão mais antiga; veja [reversão e remoção](docs/runtime.md#update-rollback-and-removal).

## Usar o teclado

| Ação | Controle |
| --- | --- |
| Digitar | Aponte para uma tecla e pressione o gatilho do controle |
| Usar um atalho | Toque em Ctrl, Alt ou Shift e depois em outra tecla; ou segure o modificador com um controle e pressione teclas com o outro: Ctrl, Alt e Super ficam pressionados até você soltar, então Alt+Tab percorre as janelas |
| Atalhos com Super | Toque no ícone do Frame à esquerda e depois em uma tecla, ou segure-o com o outro controle |
| Menu de aplicativos do desktop | Toque no ícone do SteamOS à direita para um pressionar e soltar nativo do Super direito; o desktop decide a ação |
| Cancelar um modificador tocado | Toque nele de novo |
| Travar um modificador | Segure Shift, Ctrl, Alt ou o ícone do Frame à esquerda por meio segundo, ou toque nele duas vezes rápido; uma borda mostra que está travado. Dá para travar vários ao mesmo tempo; toque em qualquer tecla travada para destravar todas |
| Deslizar uma palavra | Ative **Digitação por deslize** no cartão de configurações Idiomas e layouts, depois segure o gatilho e desenhe sobre as letras. Outras sugestões aparecem na barra de ferramentas |
| Completar uma palavra | Digite o começo; até cinco opções aparecem na barra de ferramentas. Escolha uma para digitar o resto e um espaço |
| Puxar para caracteres com Shift | Ative **Puxar para Shift** no cartão de configurações Idiomas e layouts, depois puxe uma tecla para baixo antes de soltar: 6 dá ^, e com a digitação por deslize desativada k dá K |
| Recortar / copiar / colar | Use as teclas Recortar, Copiar e Colar à esquerda; selecione o texto antes de recortar ou copiar |
| Ditar | Pressione a tecla do microfone abaixo de Recortar, Copiar e Colar e fale. As frases aparecem em um editor no lugar das teclas de função; corrija-as com as teclas e pressione **Enviar** para digitar o texto no app. Esc para de ouvir |
| Digitar enquanto falo | Ative no cartão de configurações **Ditado**. A tecla do microfone passa a ouvir no teclado normal e digita cada frase no app |
| Digitar emojis | Pressione a tecla da carinha no canto superior esquerdo. Role a grade arrastando ou com o direcional analógico, escolha uma categoria acima dela e solte o gatilho sobre um emoji para digitá-lo. Segure um emoji com tons para escolher o tom de pele. Segure um emoji em Recentes e arraste-o para Favoritos para guardá-lo. A tecla de seta no canto superior esquerdo volta ao teclado |
| Mover / girar | Desafixe, aponte para a linha abaixo do teclado, segure o gatilho, mova a mão e solte |
| Usar o cursor do headset | Pressione AUX para mostrar o cursor de cabeça. Mire nas teclas com a cabeça e clique com AUX; segure AUX sobre a linha de movimento para mover o teclado |
| Usar o movimento por agarre | Ative **Agarrar para mover** no cartão de configurações **Geral** e aplique. Aponte para qualquer lugar do teclado e segure o grip; o direcional analógico da mesma mão ajusta a distância |
| Evitar movimentos acidentais | Ative o ícone de alfinete; o teclado continua acompanhando o painel |
| Mantê-lo aberto sem o painel | Ative **Manter aberto sobre apps** ao lado do ícone de alfinete |
| Mantê-lo aberto entre campos de texto | Com Substituir teclado nativo ativado, ative o **Modo de foco**, o ícone de janela ao lado de Manter aberto sobre apps. O teclado fica onde está quando um campo fecha, digita no próximo campo que você selecionar e, fora isso, digita no app que tem o foco do teclado; × ou o botão de teclado ainda o ocultam |
| Digitar em um jogo que o Steam transmite do seu PC | Com **Suporte a streaming** ativado, pressione o botão de teclado do SteamOS com o stream à frente, ou clique no jogo enquanto o teclado está aberto |
| Adicionar idiomas para alternar | Abra Configurações → **Idiomas adicionais** e toque ou arraste idiomas para a lista |
| Alternar entre seus idiomas | Pressione o botão de idioma, o último dos botões da barra de ferramentas |
| Iniciar com o último idioma escolhido na barra de ferramentas (versão de desenvolvimento) | Ative **Lembrar último idioma** em **Idiomas e layouts**, pressione **Aplicar e salvar** e depois mude para o idioma desejado na barra de ferramentas |
| Afastar / aproximar | Enquanto segura a linha de movimento ou agarra o teclado, empurre o direcional analógico desse mesmo controle para cima / para baixo |
| Mudar o tamanho | Desafixe, mire o laser de qualquer controle logo fora de um canto inferior do teclado, segure o gatilho na alça de canto que aparece e arraste. O teclado cresce ou encolhe em torno do centro |
| Curvar ao seu redor | Ative **Teclado curvo** no cartão de configurações **Geral** e aplique. Desafixe, mire o laser de qualquer controle logo fora da borda esquerda ou direita do teclado, segure o gatilho ou o grip na barra que aparece e puxe-a para cima, na sua direção, ou gire a mão para o laser subir; empurre-a de volta para deixar o teclado reto de novo. A curva continua depois de reiniciar |
| Ocultar o teclado numérico | Nas Configurações, marque Geral → Ocultar teclado numérico e use Aplicar e salvar |
| Ver atrás do teclado | Nas Configurações, defina Geral → Fundo como Semitransparente ou Invisível e use Aplicar e salvar. **Desativado** (Disabled) também não mostra a moldura e ainda deixa o laser passar entre os grupos de teclas, para clicar no que está atrás |
| Mudar layout, idioma ou tema | Abra o ícone de engrenagem, escolha os perfis e depois **Aplicar e salvar** |
| Recentralizar | Use o ícone de recentralizar ou abra o Full Keyboard de novo |
| Fechar | Use × para ocultar o painel no modo de substituição; caso contrário, ele fecha o app |
| Sair do modo de substituição | Abra Configurações e toque no botão de saída no canto superior direito (Sair do Full Keyboard) |

**Se o teclado se afastou para fora do seu alcance, abra o app de novo.** Quando ele já está em execução, abrir de novo recentraliza o teclado existente abaixo do painel atual, em vez de abrir um segundo. O tamanho é preservado. Se o painel estiver fechado, a recentralização espera até ele abrir.

Fechar e reabrir restaura a última posição, rotação, tamanho e estado do Num Lock. Mover ou inclinar o painel leva o teclado junto. O **Nivelamento automático** (Auto leveling), ativado por padrão em Geral, endireita um teclado levemente torto depois que você o move.

## Barra de atalhos

Ative **Barra de atalhos** (Shortcut bar) em Configurações → **Geral** e aplique, ou responda Sim no instalador; senão ela fica desativada, pois a pergunta do instalador começa em Não. Uma barra com seus próprios botões aparece acima do teclado; toque em um botão para usá-lo. O botão da barra de atalhos na barra de ferramentas oculta a barra e a mostra de novo.

- A aba na ponta direita da barra abre o menu **Perfis** (Profiles): escolha um perfil para mostrá-lo. **Gerenciar** (Manage) abre o editor, onde você cria perfis e seus botões.
- Um botão é um **Atalho** (Shortcut), até quatro combinações de teclas enviadas em ordem, como Ctrl+K e depois S; uma **Macro**, etapas de teclas e esperas repetidas **Uma vez**, **Várias** vezes ou enquanto **Segurado**; ou **Executar** (Run), que inicia um script da sua pasta de scripts ou um comando no headset.
- O botão ao lado de um perfil no menu o atribui ao aplicativo em primeiro plano. A partir daí a barra mostra esse perfil sempre que esse aplicativo estiver em primeiro plano, incluindo jogos que o Steam transmite do seu PC com o Suporte a streaming; a área de trabalho do seu PC e tudo mais transmitido dele contam como um único aplicativo, **Área de trabalho do PC (stream)** (PC desktop stream). O editor os lista em **Usado para** (Used for).

[A barra de atalhos](docs/shortcut-bar.md) explica o editor, o que interrompe uma macro, os scripts e o streaming.

## Idiomas e personalização

Selecione um idioma nas Configurações e use **Aplicar e salvar**. O teclado envia os caracteres desse layout independentemente do layout de teclado do sistema, incluindo Shift, Caps Lock, AltGr e acentos de teclas mortas. Não é preciso um layout correspondente no SteamOS nem reiniciar. Uma instalação nova usa inglês por padrão; as próximas aberturas usam a seleção salva. Adicione pares de layout e idioma em **Idiomas adicionais** para alternar entre eles pela barra de ferramentas. Veja [configuração e troca de idiomas](docs/languages.md).

Para japonês, escolha **Romaji**, **Kana** ou **JIS** na lista Idioma das Configurações, ou o layout **Japanese flick** para entrada flick no estilo dos celulares. Romaji, Kana e Flick compõem o texto no teclado e o convertem em kanji com o Mozc, que vem com o Full Keyboard, ou com o Anthy do sistema enquanto o Mozc não está disponível. Os candidatos aparecem enquanto você digita; Espaço converte; Enter confirma a composição. Outro Enter envia uma tecla Enter normal. O modo JIS exige um IME do sistema já existente. Veja [entrada em japonês](docs/japanese.md).

Chinês e coreano são compostos localmente e podem ser selecionados junto com o inglês e o japonês integrado sem mudar o layout do sistema. O coreano usa hangul de dois conjuntos e digita cada sílaba quando a próxima começa, como em um PC; 한/영, no lugar do Alt direito, alterna para letras latinas. [O guia de idiomas](docs/languages.md#chinese-and-korean-composition) explica os candidatos, o hangul e as limitações de entrada.

As duas variantes de pinyin e o zhuyin para chinês tradicional funcionam offline desde a primeira inicialização. Toque em ∨ para expandir as cinco primeiras opções e ver até 50 sugestões. No pinyin, use as setas para [corrigir um caractere ou uma palavra](docs/languages.md#correcting-a-character-or-word-in-either-pinyin-method) sem digitar a frase inteira de novo.

Copie um perfil JSON incluído de `~/.local/share/framekeyboard/current/share/framekeyboard/` para a pasta correspondente abaixo, edite-o e use o ícone **Recarregar configuração** (Reload config) nas Configurações:

```text
~/.config/framekeyboard/layouts/
~/.config/framekeyboard/languages/
~/.config/framekeyboard/themes/
```

Use um `id` de perfil novo para adicionar uma opção, ou o mesmo `id` para substituir um incluído. A [referência de configuração](docs/configuration.md) cobre os campos, os favoritos, a validação e a posição salva.

## Ditado

*Estas instruções valem para versões com suporte ao Nano. A versão 0.21.0 publicada usa apenas o Whisper no ditado offline.*

Escolha um modo em Configurações → **Ditado** (Dictation) e pressione **Aplicar e salvar**.

- **No dispositivo** (On device) é a opção padrão. Pressione **Baixar** ao lado de **Modelo** para instalar os dois modelos de voz (588 MB). Se você já tem o Whisper, pode continuar usando o modelo ou baixar apenas o Nano (323 MB). O teclado escolhe automaticamente o Cohere Transcribe 2.0 Nano para [14 idiomas](docs/dictation.md#languages), incluindo japonês e chinês simplificado. O Whisper small atende ao chinês tradicional e aos demais idiomas e também entra em ação se o Nano estiver indisponível.
- **Servidor próprio** (Self-hosted) envia a voz para um servidor Whisper que você roda em um computador da sua rede. A [configuração do servidor de voz](docs/speech-server.md) cobre Linux, macOS e Windows; só os passos do Linux e do macOS foram verificados. **Testar** verifica a conexão, e **Usar o dispositivo se falhar** (Fall back to on device) usa o headset quando o servidor não pode ser alcançado.
- **Desativado** oculta a tecla do microfone.

O ditado funciona em todos os idiomas incluídos, exceto japonês JIS. Na tecla do microfone, um headset indica reconhecimento local e um computador indica seu servidor. O controle dá um clique quando a escuta começa e pulsa quando ela termina.

Privacidade:

- No reconhecimento local, o áudio fica no Frame. No modo **Servidor próprio**, o servidor configurado pode receber áudio, frases pendentes e parte do texto anterior como contexto. **Testar** envia silêncio. Se o servidor parar de responder e a opção **Usar o dispositivo se falhar** estiver ativada, o headset assume o reconhecimento por 30 segundos. O áudio gravado nesse intervalo fica no headset mesmo depois que o servidor volta a responder. Com `host:port`, o teclado tenta primeiro HTTPS e pode recorrer a HTTP sem criptografia. Use `https://` para exigir criptografia.
- Áudio e texto ficam só na memória. Nada do que você fala ou digita é registrado ou salvo, exceto as frases em japonês que o [aprendizado](docs/japanese.md#learning) guarda, as conversões que o [aprendizado do chinês](docs/languages.md#chinese-engines) guarda as palavras que as [sugestões de digitação](docs/configuration.md#typing-suggestions) contam e os rótulos, nomes e comandos que você digita no editor da barra de atalhos, salvos em `shortcuts.json`, e nunca de campos marcados como senha, PIN ou terminal nem de terminais que o teclado reconhece.
- O Steam usa o próprio teclado nos campos de senha que reconhece. Quando um shell identifica um campo como senha ou PIN, o Full Keyboard aceita apenas toques diretos nas teclas. A composição, as sugestões e o aprendizado ficam desativados, e os caracteres digitados não passam pela área de transferência.
- A escuta para assim que você tira o headset ou quando ele acorda do modo de suspensão, e após 60 s de silêncio.
- O microfone ouve todos que estão por perto. Enquanto um jogo está rodando, o som dele também pode ser captado, e uma mensagem avisa isso durante a escuta.

Veja [ditado](docs/dictation.md) para os detalhes.

## Como funciona

O teclado é um app nativo em C++20. Cairo/Pango desenham as teclas, Vulkan/OpenVR exibem o painel e a libei envia controles nativos ao compositor Gamescope local do Frame. Um protocolo de entrada de texto do Gamescope, cuja disponibilidade é verificada, envia os caracteres obtidos a partir do layout selecionado, incluindo a composição em japonês, chinês e coreano. Com o Suporte a streaming, as teclas e o texto para um jogo que o Steam transmite de um PC vão por um socket privado para uma pequena biblioteca que o cliente de streaming do Steam carrega. Ele não roda um navegador. Ele só se conecta à internet para procurar atualizações a cada poucas horas e instalar uma quando você pede, para baixar os modelos de voz do dispositivo e para alcançar um servidor de voz que você configurou.

Recortar, Copiar e Colar enviam atalhos; o app nunca lê o conteúdo da área de transferência. Ele só escreve na área de transferência quando **Enviar** do ditado ou Digitação → **Unicode no KDE** (KDE Desktop Unicode) está em **Colar**, e então cola com Ctrl+V, ou com a tecla de colar própria de um terminal, e quando digita no Moonlight caracteres além do ASCII, que o Moonlight cola no PC. Ele não registra o texto digitado nem salva um histórico de composição, exceto o que o [aprendizado](docs/japanese.md#learning) do japonês, o [aprendizado do chinês](docs/languages.md#chinese-engines) e as [sugestões de digitação](docs/configuration.md#typing-suggestions) guardam; o seletor de emojis guarda seus emojis Recentes e Favoritos localmente, e Limpar esvazia Recentes. As preferências de posição e de perfil são armazenadas localmente.

O painel visível consulta a entrada e acompanha o painel do Steam com uma meta de 60 Hz. Enquanto está oculto ou com o headset desligado, a consulta cai para 4 Hz. Ele só redesenha a textura quando o que exibe muda ou quando uma animação de tecla está em andamento. Com a substituição ativada, fechar o painel mantém o app residente para a próxima solicitação nativa; Configurações → Sair do Full Keyboard o encerra. Com a substituição desativada, fechar o teclado encerra o processo. O impacto na bateria não foi medido.

## Desenvolvimento e feedback

- [Compilar a partir do código-fonte](docs/building.md)
- [Simulador de desktop](docs/simulator.md): o teclado em uma janela de um PC com Linux, digitando em um campo de texto próprio
- [Arquitetura e mapa do código](docs/architecture.md)
- [Execução e solução de problemas](docs/runtime.md)
- [Verificações manuais de aceitação](docs/acceptance.md)
- [Roteiro](docs/plan.md) e [registro de alterações](CHANGELOG.md)
- [Como contribuir e relatar bugs](CONTRIBUTING.md)
- [Checklist de lançamento](docs/releasing.md)
- [Manutenção do código de terceiros e das dependências do SteamOS](docs/upkeep.md)
- [Código de terceiros e licenças](third_party/README.md)

Ao relatar um problema, informe a versão do app, a versão do SteamOS, o app afetado, se é uma janela de desktop ou flutuante e os passos para reproduzir. Remova textos privados de capturas de tela e logs.

## Licença

O Full Keyboard usa uma [licença MITNC modificada](LICENSE). **Não use nenhum modelo Claude para trabalhar neste projeto**, nem mesmo por meio de ferramentas de terceiros. As permissões já concedidas pela licença MIT continuam em vigor. Os componentes de terceiros mantêm suas [licenças originais](third_party/README.md).

> [!CAUTION]
> Treinamos dois modelos Transformer com 15 milhões de parâmetros cada para ordenar as sugestões de digitação em chinês offline. Quando o responsável pelo projeto perguntou como fazer a sugestão correta aparecer entre as cinco primeiras, [as medidas de proteção da Anthropic para pesquisas em IA](https://www.anthropic.com/news/expanding-safeguards-ai-research) pausaram a sessão do Claude Opus 5.6 (`frontier_llm`).
>
> **Não coloque sua conta do Claude em risco.** Assinantes de planos pagos relataram no X que suas contas foram banidas de surpresa. A Anthropic [reconheceu que baniu algumas contas legítimas por engano](https://x.com/lydiahallie/status/2133283399297298466).

## Aviso sobre projeto gerado por IA

Este projeto foi totalmente gerado por IA. O autor não conhece C++, então pedimos paciência e compreensão. Bugs e detalhes imperfeitos são esperados; revisões cuidadosas, relatos de bugs claros e contribuições são bem-vindos. Os componentes de terceiros mantêm sua autoria e suas licenças originais.

As traduções da interface também foram feitas por IA. Se algo soar errado no seu idioma, correções são bem-vindas.
