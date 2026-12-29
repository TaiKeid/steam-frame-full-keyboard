# Full Keyboard for Steam Frame

<p align="center"><a href="README.md">English</a> | <a href="README.ja.md">日本語</a> | <a href="README.zh-Hans.md">简体中文</a> | <a href="README.ru.md">Русский</a> | <b>Español</b> | <a href="README.pt-BR.md">Português (Brasil)</a> | <a href="README.de.md">Deutsch</a> | <a href="README.fr.md">Français</a></p>

Una alternativa de tamaño completo al teclado virtual integrado de Steam Frame, pensada para el uso diario en el visor. Añade teclas de flecha de verdad, teclado numérico, Ctrl y Alt, y teclas dedicadas para Cortar, Copiar y Pegar, además de escritura deslizante, dictado y emojis, en 47 idiomas.

![Full Keyboard for Steam Frame](docs/images/keyboard-tilted.png)

## Instalación rápida

<p align="center"><a href="https://github.com/TaiKeid/steam-frame-full-keyboard/releases/latest/download/Full_Keyboard_installer-aarch64.AppImage"><img src="docs/images/install-button.es.svg" alt="Descargar el instalador de Full Keyboard"></a></p>
<p align="center"><sub>Este instalador es para el Steam Frame, no para PC.</sub></p>

[SteamVR en Linux (experimental)](docs/pc-linux.md)

1. Abre esta página en el navegador del Steam Frame y descarga el instalador con el botón de arriba.
2. Abre la carpeta donde se guardó, normalmente **Descargas**, y haz doble clic en el instalador. El navegador no puede abrirlo.
3. Cuando te pregunte si quieres abrir el archivo, elige sí, y cuando te pregunte si confías en él, elige sí también. Solo ocurre la primera vez.
4. Sigue los pasos del instalador.

Para instalar desde una terminal, consulta [Instalación manual](#instalación-manual).

## Qué hace

- Distribución de tamaño completo con F1–F12, teclas de navegación, flechas, un teclado numérico que puedes ocultar y teclas Shift, Ctrl y Alt que se bloquean al mantenerlas pulsadas.
- Teclas dedicadas de Cortar, Copiar y Pegar que envían Ctrl+X, Ctrl+C y Ctrl+V, o las teclas propias de un terminal, como Ctrl+Shift+C y Ctrl+Shift+V.
- Dictado: habla en lugar de escribir, con reconocimiento en el visor o en tu propio servidor de voz Whisper. Corrige el texto en un editor y envíalo, o deja que **Escribir mientras hablo** (Type as I speak) escriba cada frase directamente en la app. Consulta [dictado](#dictado).
- Escritura deslizante para inglés, alemán, francés, español, italiano, portugués, polaco, neerlandés, sueco, ucraniano, ruso, chino pinyin y [25 idiomas más](docs/configuration.md#swipe-typing), del checo al árabe y el hebreo. La escritura deslizante funciona con la tecnología "FUTO Swipe".
- Sugerencias de escritura, activadas por defecto, en los idiomas que tienen escritura deslizante: hasta cinco formas de completar la palabra que escribes, con las que más usas primero.
- Conversión de japonés con Mozc, con candidatos mientras escribes, y un teclado flick japonés de 12 teclas como el de los móviles.
- **Tirar para Mayús**: tira de una tecla hacia abajo para obtener su carácter con Mayús; por ejemplo ^ en la tecla 6, o una mayúscula mientras la escritura deslizante está desactivada.
- Un selector de emojis con Recientes, Favoritos que se ordenan arrastrando, categorías y tonos de piel.
- **Mantener abierto sobre apps** (Stay open over apps): el teclado se queda en su sitio cuando se cierra el panel, para escribir en ventanas que flotan en el mundo; apunta a una ventana flotante para hacer clic en ella con el láser de SteamVR.
- **Modo de foco** (Focus mode): con el reemplazo nativo, el teclado sigue visible cuando se cierra un campo de texto, listo para el siguiente campo o app, y avisa cuando escribiría en una ventana que no puedes ver.
- Activa **Compatibilidad con streaming** para escribir en juegos y aplicaciones sin RV a través de Steam Remote Play. Consulta la guía de [juegos en streaming](docs/streamed-games.md#through-steams-own-streaming-streaming-support).
- La **Barra de atajos** coloca atajos, macros y comandos sobre el teclado. Puedes asignar un perfil a cada aplicación. Consulta [la barra de atajos](docs/shortcut-bar.md).
- Escritura con el láser del mando, con clics hápticos y respuesta al pasar por encima, además de sonidos de tecla opcionales con seis efectos.
- Muévelo con el asa de debajo del teclado o agarrándolo, cambia su tamaño desde cualquiera de las esquinas inferiores, cúrvalo a tu alrededor, ánclalo en su sitio y deja que la nivelación automática lo enderece después de moverlo.
- Seguimiento del panel, posición guardada y recuperación volviendo a abrirlo para recentrarlo.
- Veinticinco temas, claros y oscuros y uno de alto contraste, que se eligen viendo una vista previa del teclado, con una opción de Fondo transparente. Las distribuciones, los idiomas y los temas son archivos JSON editables, que se eligen en un menú de ajustes dentro de la RV.
- Reemplazo opcional del teclado nativo, inicio con SteamOS y actualizaciones desde la app con reversión automática.
- Un protocolo de integración experimental que permite a shells alternativos de Steam Frame alojar el teclado: abrirlo, colocarlo, darle estilo y actualizarlo. Consulta [integración con shells](docs/integration.md).
- Inglés, español, chino simplificado y tradicional, japonés, alemán, francés, portugués, coreano, árabe, italiano, hindi, ruso, turco, indonesio, polaco, neerlandés, vietnamita, tailandés, ucraniano, sueco, finés, danés, noruego, checo, húngaro, rumano, griego, eslovaco, hebreo, croata, esloveno, malayo, estonio, letón, lituano, búlgaro, catalán, serbio, persa, filipino, islandés, georgiano, armenio, kazajo, azerí, macedonio y albanés, cada uno con su distribución nacional estándar, y con teclados regionales y alternativos para muchos de ellos. El chino tiene pinyin simplificado y tradicional, y el tradicional también tiene zhuyin, cangjie y quick; el coreano usa hangul de dos grupos.

![Escritura deslizante, entrada en japonés, dictado, emojis y Ajustes de Full Keyboard en Steam Frame](docs/images/full-keyboard-demo.webp)

*Escritura deslizante, entrada en japonés, dictado, el selector de emojis y Ajustes, grabados en Steam Frame con una versión anterior de Full Keyboard.*

## Instalación en Steam Frame

- **Sin sudo, acceso root ni contraseña de administrador.** Full Keyboard se instala en tu carpeta personal con tu propio usuario. Nunca necesitas poner una contraseña en el Steam Frame ni activar el modo de desarrollador.
- **Una instalación y después actualizaciones desde la propia app.** Tras la primera instalación, Ajustes encuentra las nuevas versiones y las instala con un botón, y vuelve a la versión anterior si una nueva no consigue arrancar.
- **Sobrevive a reinicios y actualizaciones de SteamOS.** Con **Iniciar con SteamOS** activado, se inicia oculto en segundo plano tras cada arranque. Las actualizaciones de SteamOS no tocan tu carpeta personal, así que el teclado y tus ajustes se conservan.
- Full Keyboard deja intactos los archivos de Steam y SteamOS. Con **Compatibilidad con streaming**, un ajuste de tu carpeta personal carga una biblioteca auxiliar al iniciar Steam. Si falla la comprobación, Steam se inicia sin ella.
- **Uso de memoria.** El visor carga un solo modelo de voz a la vez y lo libera tras unos 60 segundos sin reconocimiento local. La conversión de japonés y chino solo funciona mientras el idioma está añadido. Al desactivar la escritura deslizante se libera su modelo. Las sugerencias liberan su lista de palabras tras cinco minutos sin escribir y el selector de emojis libera sus imágenes al cerrarse. El teclado solo redibuja las teclas que cambian. Cuando está oculto o te quitas el visor, se actualiza cuatro veces por segundo.

## Dónde funciona

En Steam Frame, selecciona un campo de texto en el panel, en una aplicación de escritorio o en una ventana flotante y escribe con el láser del mando.

El instalador ofrece **Reemplazar teclado nativo** e **Iniciar con SteamOS**. Con ambas opciones activadas, Full Keyboard se inicia en segundo plano al iniciar sesión y aparece en los campos compatibles. Si no está disponible, se abre el teclado de Steam. Consulta [sustitución del teclado nativo](docs/native-replacement.md).

Normalmente el teclado vive en el panel: al cerrar el panel se oculta y libera su entrada, y al volver a abrirlo reaparece. Activa **Mantener abierto sobre apps**, junto al anclaje, para mantenerlo en el mundo después de cerrar el panel. Apunta con cualquiera de los mandos a una tecla y aprieta el gatillo; un punto muestra adónde apunta cada uno. Con Reemplazar teclado nativo activado, una solicitud de teclado de una ventana anclada en el mundo abre Full Keyboard allí mismo.

La [aplicación experimental para PC con Linux](docs/pc-linux.md#launch) escribe en la ventana activa de KDE Plasma con Wayland. Abre el escritorio de SteamVR y pulsa el botón del teclado. También funciona con otros visores. Steam se encarga de su buscador y de las solicitudes de teclado de otras aplicaciones de RV.

[Empareja los dispositivos](docs/pc-linux.md#sync-with-steam-frame) para cambiar entre las ventanas de Steam Frame y el escritorio del PC sin cerrar el teclado. El teclado conserva su tamaño y posición. Ambos dispositivos necesitan versiones compatibles. La versión 0.22.1 para Steam Frame aún no permite emparejarlos.

Para juegos sin RV con Steam Remote Play, activa **Reemplazar teclado nativo** y **Compatibilidad con streaming** en Steam Frame. Reinicia SteamOS si te lo pide. En un PC con Linux emparejado, el [**Modo complementario de Steam Frame**](docs/pc-linux.md#flatscreen-steam-remote-play) permite que el propio PC introduzca el texto. Moonlight usa su propio sistema de entrada. Consulta la guía de [juegos en streaming](docs/streamed-games.md).

Si tienes problemas con el foco o los métodos de entrada, consulta la [solución de problemas](docs/runtime.md). Para probar el teclado en Linux sin visor, usa el [simulador de escritorio](docs/simulator.md), que escribe en su propio campo de texto.

## Instalación manual

El paquete de la versión no necesita herramientas de IA, compilación, `sudo` ni acceso de escritura a SteamOS.

En los paquetes posteriores a 0.22.0, la primera instalación usa las opciones predeterminadas de la AppImage y abre **Full Keyboard**. Así se activan el reemplazo del teclado nativo, el inicio con SteamOS y, si está disponible, la compatibilidad con streaming. Para instalar sin configurar ni abrir la aplicación, usa `bash install.sh --no-defaults`. La versión 0.22.0 y las anteriores ya se instalaban así y no aceptan esa opción.

1. En el **Steam Frame**, abre la [página de versiones de GitHub](https://github.com/TaiKeid/steam-frame-full-keyboard/releases) en un navegador. Descarga `framekeyboard-0.22.1-aarch64.tar.gz` y `SHA256SUMS` de los archivos de la versión en **Descargas**. No descargues para esta instalación el archivo de código fuente que GitHub genera automáticamente.
2. Abre un terminal en el entorno de escritorio del Steam Frame y ejecuta:

   ```sh
   cd ~/Downloads
   sha256sum -c SHA256SUMS
   tar -xzf framekeyboard-0.22.1-aarch64.tar.gz
   cd framekeyboard-0.22.1-aarch64
   bash install.sh
   ```

   Continúa solo si la suma de verificación indica `OK`. Para una versión más reciente, usa los nombres de su archivo y de su directorio extraído.
3. Vuelve al panel del Steam Frame. Si **Full Keyboard** está cerrado, ábrelo desde el lanzador de apps o ejecuta el siguiente comando.

   ```sh
   ~/.local/bin/framekeyboard
   ```

La instalación añade una entrada de aplicación de escritorio llamada **Full Keyboard**. Si además quieres un acceso directo en la biblioteca de Steam, usa la opción **Añadir un juego que no es de Steam** (Add a Non-Steam Game) de Steam y selecciona Full Keyboard. Un acceso directo creado a mano tiene su propio nombre; si hace falta, cambia el nombre de un acceso directo antiguo de FrameKeyboard en sus Propiedades.

Todo se instala dentro de tu directorio personal. `install.sh` conserva los ajustes y los perfiles personalizados, sustituye la versión de producción actual y no modifica archivos de Steam. Se conservan las instalaciones de desarrollo y los directorios de versiones antiguas sin marcar. Los nombres de archivo y los comandos internos siguen siendo `framekeyboard`.

El teclado busca una nueva versión estable cada pocas horas y pone un punto en el botón de Ajustes cuando la hay. Para actualizar, abre Ajustes y pulsa **Descargar e instalar actualización** arriba en el centro, o **Buscar actualizaciones** en el mismo sitio para comprobarlo ahora. El teclado verifica el archivo, lo instala y se reinicia, conservando tus ajustes. La versión de producción anterior se mantiene hasta que la nueva confirma que ha arrancado bien, y entonces se elimina. Si el arranque falla, se revierte automáticamente. Consulta [actualizaciones](docs/updates.md).

Para desinstalarlo, ejecuta `bash ~/.local/share/framekeyboard/current/uninstall.sh`. Detiene el teclado y sus procesos auxiliares, elimina la app, su servicio de inicio, el ajuste de la Compatibilidad con streaming para el inicio de Steam, el lanzador, la entrada del menú, y las imágenes de los temas y los nombres de apps que encontró la barra de atajos, que guarda en tu carpeta de caché, y conserva tus ajustes, los perfiles de tu barra de atajos y los scripts de `~/.config/framekeyboard/scripts/` salvo que añadas `--purge`, que los borra todos. Se vuelve a usar el teclado de Steam. Consulta [reversión y desinstalación](docs/runtime.md#update-rollback-and-removal). El botón **Desinstalar** del instalador hace lo mismo y pregunta si quieres conservarlos.

Para una actualización manual, cierra primero Full Keyboard. Con el reemplazo nativo activado, usa Ajustes → Salir de Full Keyboard. Descarga los archivos de la nueva versión y repite los pasos de instalación. `install.sh` permite reinstalar la misma versión o instalar una anterior, y se niega a hacerlo mientras Full Keyboard se está ejecutando. El instalador también actualiza, baja de versión o reinstala, conservando tus ajustes, y antes cierra Full Keyboard si está en marcha. Revertir a mano significa reinstalar un paquete de una versión anterior; consulta [reversión y desinstalación](docs/runtime.md#update-rollback-and-removal).

## Usar el teclado

| Acción | Control |
| --- | --- |
| Escribir | Apunta a una tecla y pulsa el gatillo del mando |
| Usar un atajo | Toca Ctrl, Alt o Shift y después otra tecla; o mantén el modificador con un mando y pulsa teclas con el otro: Ctrl, Alt y Super siguen pulsados hasta que lo sueltes, así Alt+Tab recorre las ventanas |
| Atajos con Super | Toca el icono de Steam Frame de la izquierda y después una tecla, o mantenlo con el otro mando |
| Menú de aplicaciones del escritorio | Toca el icono de SteamOS de la derecha para una pulsación nativa de Super derecho; el escritorio decide qué hace |
| Anular un modificador tocado | Vuelve a tocarlo |
| Bloquear un modificador | Mantén Shift, Ctrl, Alt o el icono de Steam Frame de la izquierda medio segundo, o tócalo dos veces seguidas; un borde indica que está bloqueado. Puedes bloquear varios a la vez; toca cualquier tecla bloqueada para desbloquearlas todas |
| Deslizar una palabra | Activa **Escritura deslizante** en la tarjeta de ajustes Idiomas y distribuciones, mantén el gatillo y traza sobre las letras. Otras propuestas aparecen en la barra de herramientas |
| Completar una palabra | Escribe su comienzo; aparecen hasta cinco opciones en la barra de herramientas. Elige una para escribir el resto y un espacio |
| Tirar para caracteres con Mayús | Activa **Tirar para Mayús** en la tarjeta de ajustes Idiomas y distribuciones y tira de una tecla hacia abajo antes de soltarla: 6 da ^, y con la escritura deslizante desactivada k da K |
| Cortar / copiar / pegar | Usa las teclas Cortar, Copiar y Pegar de la izquierda; selecciona primero el texto al cortar o copiar |
| Dictar | Pulsa la tecla del micrófono bajo Cortar, Copiar y Pegar y habla. Las frases aparecen en un editor en lugar de las teclas de función; corrígelas con las teclas y pulsa **Enviar** para escribir el texto en la app. Esc deja de escuchar |
| Escribir mientras hablo | Actívalo en la tarjeta de ajustes **Dictado**. La tecla del micrófono escucha entonces con el teclado normal y escribe cada frase en la app |
| Escribir emojis | Pulsa la tecla de la carita arriba a la izquierda. Desplaza la cuadrícula arrastrando o con el joystick, elige una categoría encima y suelta el gatillo sobre un emoji para escribirlo. Mantén un emoji con tonos para elegir el tono de piel. Mantén un emoji en Recientes y arrástralo a Favoritos para conservarlo. La tecla de flecha de arriba a la izquierda vuelve al teclado |
| Mover / girar | Desánclalo, apunta a la línea bajo el teclado, mantén el gatillo, mueve la mano y suelta |
| Usar el cursor del visor | Pulsa AUX para mostrar el cursor de cabeza. Apunta a las teclas con la cabeza y haz clic con AUX; mantén AUX sobre la línea de movimiento para mover el teclado |
| Usar el movimiento por agarre | Activa **Agarrar para mover** en la tarjeta de ajustes **General** y aplica. Apunta a cualquier parte del teclado y mantén el agarre (grip); el joystick de esa misma mano ajusta la distancia |
| Evitar movimientos accidentales | Activa el icono de anclaje; el teclado sigue acompañando al panel |
| Mantenerlo abierto sin el panel | Activa **Mantener abierto sobre apps** junto al icono de anclaje |
| Mantenerlo abierto entre campos de texto | Con Reemplazar teclado nativo activado, activa **Modo de foco**, el icono de ventana junto a Mantener abierto sobre apps. El teclado se queda donde está cuando se cierra un campo, escribe en el siguiente campo que selecciones y, si no, en la app que tiene el foco del teclado; × o el botón de teclado siguen ocultándolo |
| Escribir en un juego que Steam retransmite desde tu PC | Con **Compatibilidad con streaming** activada, pulsa el botón de teclado de SteamOS con el stream delante, o haz clic en el juego mientras se muestra el teclado |
| Añadir idiomas entre los que cambiar | Abre Ajustes → **Idiomas adicionales** y toca o arrastra idiomas a la lista |
| Cambiar entre tus idiomas | Pulsa el botón de idioma, el último de los botones de la barra de herramientas |
| Iniciar con el último idioma elegido en la barra | Activa **Recordar último idioma** en **Idiomas y distribuciones**, pulsa **Aplicar y guardar** y luego cambia al idioma que quieras en la barra de herramientas |
| Alejar / acercar | Mientras sujetas la línea de movimiento o agarras el teclado, empuja hacia arriba / abajo el joystick de ese mismo mando |
| Cambiar el tamaño | Desánclalo, apunta el láser de cualquiera de los mandos justo por fuera de una esquina inferior del teclado, mantén el gatillo sobre el tirador de esquina que aparece y arrastra. El teclado crece o se encoge alrededor de su centro |
| Curvarlo a tu alrededor | Activa **Teclado curvo** en la tarjeta de ajustes **General** y aplica. Desánclalo, apunta el láser de cualquiera de los mandos justo por fuera del borde izquierdo o derecho del teclado, mantén el gatillo o el agarre (grip) sobre la barra que aparece y tira de ella hacia arriba, hacia ti, o gira la mano para que el láser suba; empújala de vuelta para aplanarlo. La curva se conserva al reiniciar |
| Ocultar el teclado numérico | En Ajustes, marca General → Ocultar teclado numérico y pulsa Aplicar y guardar |
| Ver detrás del teclado | En Ajustes, pon General → Fondo en Semitransparente o Invisible y pulsa Aplicar y guardar. **Desactivado** (Disabled) tampoco muestra la carcasa y además deja pasar el láser entre los grupos de teclas, para hacer clic en lo que hay detrás |
| Cambiar distribución, idioma o tema | Abre el icono del engranaje, elige los perfiles y pulsa **Aplicar y guardar** |
| Recentrar | Usa el icono de recentrar o vuelve a abrir Full Keyboard |
| Cerrar | Usa × para ocultar el panel en el modo de reemplazo; si no, cierra la app |
| Salir del modo de reemplazo | Abre Ajustes y pulsa el botón de salida arriba a la derecha (Salir de Full Keyboard) |

**Si el teclado se ha alejado fuera de tu alcance, vuelve a abrir la app.** Cuando ya se está ejecutando, abrirla de nuevo recentra el teclado existente bajo el panel actual en lugar de abrir otro. Su tamaño se conserva. Si el panel está cerrado, el recentrado espera a que se abra.

Al cerrarlo y volver a abrirlo se restauran la última posición, la rotación, el tamaño y el estado de Bloq Num. Mover o inclinar el panel arrastra el teclado consigo. **Nivelación automática** (Auto leveling), activada por defecto en General, endereza un teclado ligeramente torcido después de moverlo.

## Barra de atajos

Activa **Barra de atajos** (Shortcut bar) en Ajustes → **General** y aplica, o responde Sí en el instalador; si no, sigue desactivada, porque la pregunta del instalador empieza en No. Sobre el teclado aparece una barra con tus propios botones; pulsa un botón para usarlo. El botón de la barra de atajos en la barra de herramientas la oculta y la vuelve a mostrar.

- La pestaña del extremo derecho de la barra abre el menú **Perfiles** (Profiles): elige un perfil para mostrarlo. **Gestionar** (Manage) abre el editor, donde creas los perfiles y sus botones.
- Un botón es un **Atajo** (Shortcut), hasta cuatro combinaciones de teclas enviadas en orden, como Ctrl+K y luego S; una **Macro**, pasos de teclas y esperas repetidos **Una vez**, **Varias** veces o **Mantenido**; o **Ejecutar** (Run), que inicia un script o un comando en el dispositivo donde creaste el botón.
- Asigna un perfil con el botón que aparece junto a su nombre. Steam Frame agrupa las transmisiones normales del escritorio en una sola entrada. En SteamVR y en modo complementario, la barra sigue a la aplicación activa del PC. Cada dispositivo guarda sus propias asignaciones y comandos de **Ejecutar**.

[La barra de atajos](docs/shortcut-bar.md) explica el editor, qué detiene una macro, los scripts y el streaming.

## Idiomas y personalización

Selecciona un idioma en Ajustes y pulsa **Aplicar y guardar**. El teclado envía los caracteres de esa distribución con independencia de la distribución de teclado del sistema, incluidos Shift, Bloq Mayús, AltGr y los acentos de teclas muertas. No hace falta una distribución equivalente en SteamOS ni reiniciar. Una instalación nueva usa inglés por defecto; los inicios posteriores usan tu selección guardada. Añade pares de distribución e idioma en **Idiomas adicionales** para cambiar entre ellos desde la barra de herramientas. Consulta [configuración y cambio de idiomas](docs/languages.md).

Para japonés, elige **Romaji**, **Kana** o **JIS** en el desplegable Idioma de Ajustes, o la distribución **Japanese flick** para la entrada flick de estilo móvil. Romaji, Kana y Flick componen el texto en el teclado y lo convierten a kanji con Mozc, que viene con Full Keyboard, o con el Anthy del sistema mientras Mozc no está disponible. Los candidatos aparecen mientras escribes; Espacio convierte; Enter confirma la composición. Otro Enter envía una tecla Enter normal. El modo JIS requiere un IME del sistema ya existente. Consulta [entrada en japonés](docs/japanese.md).

El chino y el coreano se componen localmente y pueden seleccionarse junto al inglés y al japonés integrado sin cambiar la distribución del sistema. El coreano usa hangul de dos grupos y escribe cada sílaba cuando empieza la siguiente, como en un PC; 한/영, en el lugar del Alt derecho, cambia a letras latinas. [La guía de idiomas](docs/languages.md#chinese-and-korean-composition) explica los candidatos, el hangul y las limitaciones de entrada.

Ambas variantes de pinyin y el zhuyin para chino tradicional funcionan sin conexión desde el primer inicio. Pulsa ∨ para ampliar la lista de las cinco primeras opciones hasta un máximo de 50. En pinyin, usa las flechas para [corregir un carácter o una palabra](docs/languages.md#correcting-a-character-or-word-in-either-pinyin-method) sin volver a escribir toda la frase.

Copia un perfil JSON incluido desde `~/.local/share/framekeyboard/current/share/framekeyboard/` a la carpeta correspondiente de abajo, edítalo y usa el icono **Recargar configuración** (Reload config) en Ajustes:

```text
~/.config/framekeyboard/layouts/
~/.config/framekeyboard/languages/
~/.config/framekeyboard/themes/
```

Usa un `id` de perfil nuevo para añadir una opción, o el mismo `id` para sustituir uno incluido. La [referencia de configuración](docs/configuration.md) cubre los campos, los favoritos, la validación y la posición guardada.

## Dictado

Elige un modo en Ajustes → **Dictado** (Dictation) y pulsa **Aplicar y guardar**.

- **En el dispositivo** (On device) es la opción predeterminada. Pulsa **Descargar** junto a **Modelo** para instalar los dos modelos de voz (588 MB). Si ya tienes Whisper, puedes seguir usándolo o descargar solo Nano (323 MB). El teclado elige automáticamente Cohere Transcribe 2.0 Nano para [14 idiomas](docs/dictation.md#languages), entre ellos el japonés y el chino simplificado. Whisper small se encarga del chino tradicional y los demás idiomas, y también se usa si Nano no está disponible.
- **Autoalojado** (Self-hosted) envía la voz a un servidor Whisper que ejecutas en un ordenador de tu red. La [configuración del servidor de voz](docs/speech-server.md) cubre Linux, macOS y Windows; solo se han verificado los pasos de Linux y macOS. **Probar** comprueba la conexión, y **Recurrir al dispositivo** (Fall back to on device) usa el visor cuando no se puede acceder al servidor.
- **Desactivado** oculta la tecla del micrófono.

El dictado funciona en todos los idiomas incluidos excepto japonés JIS. El icono de la tecla del micrófono y del editor indica dónde se reconoce la voz. El visor representa Steam Frame, el monitor representa el PC y el servidor indica que usas tu propio servidor. El mando hace un clic cuando empieza la escucha y vibra cuando termina.

Privacidad:

- Con el reconocimiento local, el audio se queda en el Steam Frame. En modo **Autoalojado**, el servidor configurado puede recibir audio, frases pendientes y parte del texto anterior como contexto. **Probar** envía silencio. Si el servidor deja de responder y activaste **Recurrir al dispositivo**, el visor procesa la voz durante 30 segundos. El audio grabado en ese intervalo se queda en el visor aunque el servidor vuelva a responder. Con `host:port`, el teclado prueba primero HTTPS y puede recurrir a HTTP sin cifrar. Usa `https://` para exigir el cifrado.
- Full Keyboard conserva las grabaciones y los borradores en memoria y no registra lo que escribes. El [aprendizaje](docs/japanese.md#learning) de japonés, el [aprendizaje del chino](docs/languages.md#chinese-engines) y las [sugerencias de escritura](docs/configuration.md#typing-suggestions) pueden guardar palabras y conversiones en el dispositivo. El editor de atajos guarda etiquetas y comandos en `shortcuts.json`.
- Steam usa su propio teclado en los campos de contraseña que reconoce. Si un shell marca un campo como contraseña o PIN, Full Keyboard solo admite pulsaciones directas. Desactiva la composición, las sugerencias y el aprendizaje, y no copia los caracteres al portapapeles.
- La escucha se detiene en cuanto te quitas el visor o este despierta del modo de suspensión, y tras 60 s de silencio.
- El micrófono oye a todos los que están cerca. Mientras se ejecuta un juego, también puede captar su sonido, y un mensaje lo indica mientras escucha.

Consulta [dictado](docs/dictation.md) para más detalles.

## Cómo funciona

Full Keyboard dibuja las teclas con Cairo y Pango y las muestra con Vulkan y OpenVR. En Steam Frame envía la entrada a través de Gamescope. En un PC con Linux utiliza el permiso de escritura de KDE. El visor busca actualizaciones en línea y descarga los modelos de voz por separado. El dictado con servidor propio se conecta al servidor que elijas.

**Ajustes → Sincronización de dispositivos** viene activada. Steam Frame escucha en el puerto 48732 por UDP y TCP. Elige **Iniciar emparejamiento** en el PC e introduce el código de seis cifras que aparece en Steam Frame. Solo se sincronizan ajustes y perfiles durante la sesión de SteamVR vinculada al PC activo. Los scripts, comandos y direcciones de servidor se guardan en cada dispositivo. Desactiva la sincronización en Steam Frame para que deje de escuchar.

Full Keyboard nunca lee el portapapeles. En Steam Frame escribe en él si eliges pegar al dictar o al escribir en el escritorio, y para enviar caracteres no ASCII a Moonlight. En el PC, **Métodos de escritura → Pegar del portapapeles** reemplaza el portapapeles con la frase entera si contiene caracteres no ASCII.

Cuando escribes a través del PC, se pausan el [aprendizaje](docs/japanese.md#learning) de japonés y el [aprendizaje del chino](docs/languages.md#chinese-engines). Las [sugerencias de escritura](docs/configuration.md#typing-suggestions) tampoco aprenden palabras nuevas. Los emojis recientes y favoritos se quedan en el dispositivo donde los elegiste.

El panel visible consulta la entrada y sigue al panel de Steam con un objetivo de 60 Hz. Mientras está oculto o con el visor apagado, la consulta baja a 4 Hz. Solo vuelve a dibujar la textura cuando cambia lo que muestra o hay una animación de tecla. Con el reemplazo activado, cerrar el panel mantiene la app residente para la siguiente solicitud nativa; Ajustes → Salir de Full Keyboard la cierra. Con el reemplazo desactivado, cerrar el teclado termina el proceso. El impacto en la batería no se ha medido.

## Desarrollo y comentarios

- [Compilar desde el código fuente](docs/building.md)
- [Simulador de escritorio](docs/simulator.md): el teclado en una ventana de un PC con Linux, escribiendo en un campo de texto propio
- [Arquitectura y mapa del código](docs/architecture.md)
- [Funcionamiento y solución de problemas](docs/runtime.md)
- [Pruebas de aceptación manuales](docs/acceptance.md)
- [Hoja de ruta](docs/plan.md) y [registro de cambios](CHANGELOG.md)
- [Contribuir e informar de errores](CONTRIBUTING.md)
- [Lista de comprobación de versiones](docs/releasing.md)
- [Mantenimiento del código de terceros y de las dependencias de SteamOS](docs/upkeep.md)
- [Código de terceros y licencias](third_party/README.md)

Al informar de un problema, indica la versión de la app, la versión de SteamOS, la app afectada, si es una ventana de escritorio o flotante y los pasos para reproducirlo. Quita el texto privado de las capturas de pantalla y los registros.

## Licencia

Full Keyboard utiliza una [licencia MITNC modificada](LICENSE). **No utilices ningún modelo de Claude para trabajar en este proyecto**, ni siquiera a través de herramientas de terceros. Los permisos ya concedidos bajo la licencia MIT siguen vigentes. Los componentes de terceros conservan sus [licencias originales](third_party/README.md).

> [!CAUTION]
> Entrenamos dos modelos Transformer de 15 millones de parámetros cada uno para ordenar las sugerencias de escritura en chino sin conexión. Cuando el responsable del proyecto preguntó cómo lograr que la sugerencia correcta apareciera entre las cinco primeras, [las medidas de protección de Anthropic para la investigación en IA](https://www.anthropic.com/news/expanding-safeguards-ai-research) pausaron la sesión de Claude Opus 5.6 (`frontier_llm`).
>
> **No pongas en riesgo tu cuenta de Claude.** Usuarios de pago han denunciado bloqueos inesperados de sus cuentas en X. Anthropic [reconoció haber bloqueado por error algunas cuentas legítimas](https://x.com/lydiahallie/status/2133283399297298466).

## Aviso sobre un proyecto generado por IA

Este proyecto está generado íntegramente por IA. El autor no conoce C++, así que te pedimos paciencia y comprensión. Es de esperar que haya errores y detalles sin pulir; las revisiones cuidadosas, los informes de errores claros y las contribuciones son bienvenidos. Los componentes de terceros conservan su autoría y sus licencias originales.

Las traducciones de la interfaz también están hechas por IA. Si algo suena mal en tu idioma, las correcciones son bienvenidas.
