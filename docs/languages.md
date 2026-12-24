# Languages and system keyboard settings

The typing language is an app setting, separate from SteamOS's interface locale.
A fresh installation starts in US English. By default, Full Keyboard starts with
the main language and layout you saved in Settings. To start with a different
keyboard without changing the main one, turn on
[Remember last language](configuration.md#additional-languages), press
**Apply and save**, then switch languages on the toolbar. The toolbar choice
includes the layout and keeps your current theme.

## Included profiles

| Language | Profile ID | Layout | Character mapping |
| --- | --- | --- | --- |
| English US | `en-us` | US QWERTY | US XKB |
| English UK | `en-gb` | UK QWERTY | UK XKB |
| English US, Dvorak | `en-us-dvorak` | US QWERTY | US Dvorak XKB; legends and swipe follow it |
| English US, Colemak | `en-us-colemak` | US QWERTY | US Colemak XKB; legends and swipe follow it |
| English US, Colemak-DH | `en-us-colemak-dh` | US QWERTY | US Colemak-DH XKB (ANSI); legends and swipe follow it |
| English US, International | `en-us-intl` | US QWERTY | US international, accents on dead keys |
| Bulgarian | `bg-bg` | US QWERTY | Bulgarian BDS |
| Bulgarian, phonetic | `bg-bg-phonetic` | US QWERTY | Bulgarian new phonetic |
| Bulgarian, traditional phonetic | `bg-bg-traditional` | US QWERTY | Bulgarian traditional phonetic |
| Portuguese, Portugal | `pt-pt` | International | Portuguese XKB |
| German | `de-de` | International | German XKB |
| French | `fr-fr` | International | French AZERTY, France |
| French, QWERTY | `fr-fr-qwerty` | US QWERTY | US international, accents on dead keys |
| French, Belgium | `fr-be` | International | Belgian AZERTY |
| Dutch, Belgium | `nl-be` | International | Belgian AZERTY |
| German, QWERTY | `de-de-qwerty` | US QWERTY | German letters on AltGr |
| Czech, QWERTY | `cs-cz-qwerty` | International | Czech with Y and Z swapped |
| Slovak, QWERTY | `sk-sk-qwerty` | International | Slovak with Y and Z swapped |
| Hungarian, QWERTY | `hu-hu-qwerty` | International | Hungarian with Y and Z swapped |
| Croatian, QWERTY | `hr-hr-qwerty` | US QWERTY | Croatian letters on AltGr |
| Polish, QWERTZ | `pl-pl-qwertz` | International | Polish typewriter arrangement |
| Turkish, F | `tr-tr-f` | International | Turkish F |
| Spanish | `es-es` | International | Spanish, Spain |
| Italian | `it-it` | International | Italian XKB |
| Spanish, Latin America | `es-419` | International | Latin American XKB |
| German, Switzerland | `de-ch` | International | Swiss German |
| French, Switzerland | `fr-ch` | International | Swiss French |
| Catalan | `ca-es` | International | Spanish with Catalan L·L |
| Serbian, Cyrillic | `sr-rs` | US QWERTY | Serbian Cyrillic |
| Serbian, Latin | `sr-rs-latin` | US QWERTY | Serbian Latin |
| Persian | `fa-ir` | US QWERTY | Persian XKB, legends right to left |
| Filipino | `fil-ph` | US QWERTY | US with AltGr accents, ñ on AltGr+N |
| Icelandic | `is-is` | International | Icelandic XKB |
| Georgian | `ka-ge` | US QWERTY | Georgian XKB |
| Armenian | `hy-am` | International | Armenian XKB |
| Kazakh | `kk-kz` | International | Kazakh XKB |
| Azerbaijani | `az-az` | International | Azerbaijani XKB |
| Macedonian | `mk-mk` | International | Macedonian XKB |
| Albanian | `sq-al` | US QWERTY | Albanian QWERTZ |
| Portuguese, Brazil | `pt-br` | Brazilian ABNT2 | Brazilian XKB, including extra slash and keypad separator |
| Russian | `ru-ru` | US QWERTY | Russian ЙЦУКЕН |
| Ukrainian | `uk-ua` | US QWERTY | Ukrainian ЙЦУКЕН |
| French, Canada | `fr-ca` | International | Canadian French, accents on dead keys |
| Arabic | `ar` | International | Arabic XKB, legends right to left |
| Croatian | `hr-hr` | International | Croatian QWERTZ |
| Czech | `cs-cz` | International | Czech QWERTZ, accented letters on the number row |
| Danish | `da-dk` | International | Danish XKB |
| Dutch | `nl-nl` | US QWERTY | US international with AltGr dead keys; ' and " stay plain |
| Estonian | `et-ee` | International | Estonian XKB |
| Finnish | `fi-fi` | International | Finnish XKB |
| Greek | `el-gr` | US QWERTY | Greek XKB, tonos and dialytika dead keys |
| Hebrew | `he-il` | US QWERTY | Hebrew SI-1452, legends right to left |
| Hindi | `hi-in` | International | Devanagari InScript |
| Hungarian | `hu-hu` | International | Hungarian QWERTZ, 0 left of 1 |
| Indonesian | `id-id` | US QWERTY | US XKB, the standard layout there |
| Latvian | `lv-lv` | US QWERTY | Latvian, letters on AltGr |
| Lithuanian | `lt-lt` | US QWERTY | Lithuanian, letters on the number row |
| Malay | `ms-my` | US QWERTY | US XKB, the standard layout there |
| Norwegian | `nb-no` | International | Norwegian XKB |
| Polish | `pl-pl` | US QWERTY | Polish programmer, letters on AltGr |
| Romanian | `ro-ro` | International | Romanian standard, ș and ț with comma below |
| Slovak | `sk-sk` | International | Slovak QWERTZ |
| Slovenian | `sl-si` | International | Slovenian QWERTZ |
| Swedish | `sv-se` | International | Swedish XKB |
| Thai | `th-th` | International | Thai Kedmanee |
| Turkish | `tr-tr` | International | Turkish Q |
| Vietnamese | `vi-vn` | US QWERTY | Vietnamese XKB, tone keys on the number row |
| Simplified Chinese | `zh-cn-pinyin` | US QWERTY | Local Pinyin with candidates |
| Traditional Chinese | `zh-tw-pinyin` | US QWERTY | Local Pinyin with Traditional output |
| Traditional Chinese, Zhuyin | `zh-tw-zhuyin` | US QWERTY | Local Zhuyin with candidates |
| Traditional Chinese, Cangjie | `zh-tw-cangjie` | US QWERTY | Local Cangjie table |
| Traditional Chinese, Quick | `zh-tw-quick` | US QWERTY | Local Quick table |
| Korean | `ko-kr` | US QWERTY | Local two-set Hangul |
| Japanese | `ja-romaji`, `ja-kana`, `ja-jis`, `ja-flick` | US, Japanese JIS, or flick 12-key (`ja-flick` only) | See [Japanese input](japanese.md) |

Open Settings, select Layout, then Language, then Apply and save. Languages
the selected layout cannot type are dimmed, and the open list says so on the
status line; choose a layout with the needed keys first
(for example International or UK for German). Choosing a layout that cannot
type the current language switches to the most likely one for it: an additional
language on that layout, another variant of the same language, the layout's own language, or US
English. Theme selection is unchanged.

Settings dims a language on any layout without a key it needs. Many listed with
International need the extra key left of Z and are dimmed on US QWERTY; the rest,
such as Czech or Finnish, work there too, without that key's characters. AltGr is the right Alt
key; its legend reads AltGr whenever the language uses it.

Accents on dead keys, such as the Czech caron or the Greek tonos, are typed before the letter,
and Shift may be pressed after the accent for a capital. On the Vietnamese
layout the number-row tone keys add a combining mark after the letter; AltGr
with the same key is a dead tone typed before the letter, which gives the
single precomposed letter that some apps handle better. Indonesian and Malay
use the US layout, which is standard there, and differ in their dictation
language. Dutch uses US international with AltGr dead keys, so an apostrophe
before n or s stays an apostrophe.

Arabic, Persian and Hebrew keys show their legends as they appear in right-to-left text,
so a bracket key shows the bracket it adds to the text. In the dictation
editor, right-to-left text aligns to the right, and the arrow keys move the
cursor the way they point on screen, stepping over a letter together with its
marks, as in Thai or Hindi. The headset's own Noto fonts draw the Arabic,
Hebrew, Devanagari, Thai and Greek legends.

Chinese Wubi, Korean Hanja conversion, Vietnamese Telex and
other Indic scripts are not included.

## Independent layout selection

The normal Frame launcher sends characters as Unicode from the profile selected
in Full Keyboard. Switch languages in Settings and Apply and save. You do not
need to install matching system layouts, change SteamOS's active layout, pass a
launch flag, or restart the app. Shift, Caps Lock, AltGr, dead-key accents and
numpad digits are resolved locally. Legend overrides remain display-only; the
profile's XKB mapping determines the characters.

Changing SteamOS to Russian, for example, does not switch the keyboard to Russian.
Updating Full Keyboard preserves your selection.
With several system layouts installed, Full Keyboard continues using its own
selected language. System layout-switch hotkeys do not change our selection.

Enter, arrows, Backspace, Tab and shortcuts remain native key events. For Latin
shortcuts, the app reads the compositor's advertised keymap and group to find the
right physical key. For example, the A shown on an AZERTY layout sends Ctrl+A,
not Ctrl+Q. Copy/Paste use the same lookup. A non-Latin target group uses its
Latin physical counterpart when the compositor exposes one. Applications still
define shortcut behavior; a compositor that supplies no usable keymap falls back
to conventional physical Latin positions.

Unicode output needs the Gamescope text connection. If it is unavailable, typing
is disabled with an error instead of falling back to a potentially wrong physical
layout. A failed single-character commit remains queued; release other held keys
and press Enter to retry without submitting a form. Hiding or cancellation clears
queued text. Character repeat starts after 500 ms, repeats at 25 Hz, and stops on
release/cancellation without replaying a backlog.

The developer `--input uinput` backend and Japanese external JIS/system-IME mode
remain physical-key modes. They still require the receiving keymap to match
`--target-language`. Integrated Japanese, Chinese, Korean and the ordinary XKB
profiles use independent Unicode output through the normal Frame launcher.

## Chinese and Korean composition

These profiles compose inside Full Keyboard, then submit Unicode text through
the same Gamescope text connection as the other layouts. English and the local
Japanese, Chinese and Korean modes can be selected in VR without changing the
system keymap or relaunching. The receiving app does not need its own IME enabled.
Shortcut and navigation actions remain native. This needs a target that takes
text: a local app that accepts Gamescope's text delivery, a Steam field through
native replacement, Moonlight ([streamed games](streamed-games.md)), or, with
Streaming support, a game Steam streams from a Windows PC.

Traditional Chinese also offers Zhuyin, Cangjie and Quick, whose keys show their
symbols or radicals. Zhuyin uses the standard keyboard, including the digit and
punctuation keys, and converts phrases as you type; finish a syllable with a tone
key, or Space for the first tone. The following keys edit the reading.

- The reading has a cursor, which starts at the end. ←/→ move it a syllable,
  Home and End to the ends, and none of them leave the reading.
- The candidates are for the phrase before the cursor, which the reading line
  highlights. Space or ↓ starts choosing: the five around the highlighted
  candidate are numbered, Space and ↓/↑ move on, 1–5 or Enter pick, and Esc
  stops. A tap picks at any time.
- A pick replaces only the highlighted text. The surrounding characters stay
  as displayed, and the cursor stays in place for further corrections.
  Enter outside choosing sends the whole line.
- New syllables and punctuation (Shift+`,` for ，) go in at the cursor and
  convert with the rest. Backspace takes the syllable before the cursor and
  Delete the one after it. Esc takes one step at a time: choosing, then a
  syllable still open, then the whole reading, and last any front the field
  refused (below). Cangjie takes up to five keys and Quick two; a third
Quick key types the highlighted character and starts the next code, as Microsoft's
Quick does. Each shows the keys as radicals, lists matching characters, longer codes after exact ones,
and types one character at a time. A code's characters come in the table's own
frequency order, which also puts a character's main codes before its second ones.
Where the table gives characters the same frequency, the commonest in Taiwan or
Hong Kong usage (`chinese/char-ranks.txt`) come first. Characters neither
source uses, those outside Big5-HKSCS (Simplified and Japanese forms, most of
Extensions A and B, which fonts often lack), compatibility forms and symbols
come after a code's common completions, together with rare completions, the
rest of Big5-HKSCS first and exact matches before completions, so every
character stays typable but none is offered before a common one. Each character is listed once.
The simulator bundles its own tables, so the order can differ from SteamOS.
Its Cangjie 5 table uses Big5 and HKSCS frequency tiers. In Quick, `hi`
offers 我 and 的 first and `ru` offers 嘅. The keyboard reads each table once
and keeps it while the language is added. On the Frame it reads the tables
SteamOS installs in `/usr/share/ibus-table/tables`. Without them those
languages stay listed, and choosing one reports the error. A reading that matches nothing stays to be corrected: other keys
are refused, and the status line says so, until Backspace fixes it or Esc cancels it.

If Cangjie or Quick cannot send a choice, the accepted characters stay in the
local composition, up to 1,024 Unicode code points. After delivery is available,
Enter submits that text in smaller pieces. A full composition refuses
more input without discarding existing text. Backspace removes one reading key,
or one retained Unicode code point when there is no reading. If submission has
already started and a piece fails, the status asks for Enter to retry only the
unsent remainder. Hiding or changing the typing context cancels queued output;
text that was already submitted is never replayed automatically.

Chinese and Korean show the reading centered in a line of its own under the
toolbar, in the place of a narrow keyboard's second toolbar row, whose buttons
sit at the line's left, with a hint for Chinese while nothing is typed, and the case fits
the keys with no empty space at the sides. Other languages on the same layout
among your languages keep the keys at that size and place, the second toolbar
row where the line would be, so switching between them moves nothing.
The candidates show in the toolbar row,
where swipe suggestions go: from its left, a clear gap after its buttons, so
the first is always in the same place, with ∨ after them while there are more; a still row ends on a
whole candidate, none cut before ∨. Drag them sideways to see more, or tap ∨ to open them all in a menu under the reading line, over the keys,
as tall as its lines up to five; a press outside the menu closes it, choosing
nothing, and the keys wait while it is open. The keys do the
rest, with no Commit or Cancel buttons.

For Chinese, type Pinyin without tone numbers. Use `v` for ü and an apostrophe
for syllable separation where needed; the reading line shows the syllables
apart, as `ni hao`. Arrow Up/Down change the highlighted candidate. In Pinyin,
Cangjie and Quick, `=` moves forward five choices and `-` moves back five.
In Zhuyin, `-` types ㄦ.
Space, number keys 1–5, or tapping a candidate selects it. The five
around the highlighted one are numbered (in Zhuyin, whose digits are tones, only
while choosing). If it covers the whole reading, selection commits the text (not in Zhuyin, below). Otherwise
the remaining reading stays available for the next selection. In ordinary Pinyin, Enter
types what is left of the reading as the letters typed, after any characters
chosen, as on a PC (`steam`, `gg`); in Zhuyin, Cangjie and Quick it submits the
current conversion. Escape discards it. A second Enter sends an ordinary Enter.
Letters typed with Shift or Caps Lock type themselves, a capital at once, after
any reading. Both Pinyin methods keep up to 72 raw keys editable, counting
apostrophes and selected prefixes. Zhuyin keeps 30 completed syllables.
Typing past the limit sends a converted prefix and continues. Simplified Pinyin
tries to free 48 keys and Traditional Pinyin tries to free 24, always at
a complete syllable boundary. Pinyin can send a shorter
prefix when the displayed alternatives disagree. For dense readings, it
also sends a prefix before another key could exceed 48 composing syllables,
normally leaving at most 32 keys before the new key.
With no safe prefix or a full retry buffer, the new
key is refused until the reading is corrected or committed. In Zhuyin, punctuation
also completes an open first-tone syllable. Both units must fit before either is
inserted. Overflow only sends old units to the left of the cursor. At Home,
commit or shorten a full reading before inserting there. If making room would
send text to the right of the cursor, or a two-unit insertion's conversion is
still pending, the key asks you to commit first and keeps the open syllable and
reading intact. A refused tone key also leaves the open syllable unchanged.

If the field refuses a prefix, it stays in the reading line for the next
commit. Esc discards the editable tail first. Another Esc discards the
retained prefix when nothing else is left.

In Traditional Pinyin, a candidate you select keeps exactly the characters
displayed. Later suffix choices, more typing and committing the reading do not
change those selected characters. Unselected words still use their usual
Traditional spellings.

Chinese types Chinese punctuation, as a PC input method does in its Chinese
mode, from the `punctuation` tables of its language file
([configuration](configuration.md)), after any reading; in Zhuyin it goes into
the reading instead:

| Keys | Simplified Pinyin | Traditional Pinyin, Cangjie, Quick | Zhuyin |
|---|---|---|---|
| `,` `.` `?` `!` | ，。？！ | ，。？！ | Shift+`,` `.` `/` `1`: ，。？！ |
| `;` `:` | ；： | ；： | Shift+`'` `;`: ；： |
| `\` | 、 | 、 | `'`: 、 |
| `'` `"` | ‘ ’, “ ” in turn | ‘ ’, “ ” in turn | |
| `(` `)` | （） | （） | （） |
| `[` `]` | 【】 | 「」 | 「」 |
| `{` `}` | | 『』 | 『』 |
| `<` `>` | 《》 | 《》 | |
| `$` `^` `_` `~` | ￥ …… —— ～ | `$` …… —— ～ | ～ |

After a digit, `.`, `,` and `:` type themselves, for 3.5, 1,000 and 10:30.
Other keys, such as `@`, `#`, `%` and `/`, type themselves too; for English
punctuation, add an English layout. The keys keep their usual legends.

For Korean, type the displayed two-set jamo. As on a PC, each syllable goes into
the field as soon as the next one starts, so only the syllable being typed waits
in the reading line, and there is no length limit. A final consonant still moves
on: 간 then ㅏ types 가 and leaves 나 open. Shift selects doubled consonants and
the shifted vowels. Caps Lock does not double jamo. With
[Pull for Shift](configuration.md#pull-for-shift) on, pulling a key down types its Shift
jamo, which the key shows, such as ㅃ over ㅂ. Backspace takes back one jamo
of the open syllable (값 → 갑), then deletes whole syllables in the field as the
app does. Enter types the open syllable and sends Enter in the same press. Esc
goes to the app at once and drops the open syllable; syllables the app refused
still go in before it, and while Enter waits to resend refused text, Enter
resends it and leaves the open syllable as it is. Space and other ordinary
keys type it before sending the key. The 한/영 key, in right Alt's place as on a
Korean PC keyboard, types the open syllable and switches the keys between Hangul
and the layout's Latin letters, whether or not English is added. A latched
Shift waits through it for the next letter. The language button still shows
한국어 and moves through your languages. Korean starts in Hangul, and returns to
it when you change language or layout or reload the config. Punctuation uses
ordinary US keys. A saved selection of the former Korean 12-key (천지인) keyboard,
including an additional language, opens as two-set Korean on US QWERTY.

Tap **中 / 英** on a Chinese keyboard to type Latin letters and ordinary
punctuation, even without an English profile. Tap **英 / 中** to return.
The first symbol shows the current mode. Switching commits the open conversion
first. If the field refuses it, the reading and mode stay in place. The
language picker remains separate. Changing the language or layout or reloading
the configuration resets the mode.

Quick English uses the English (US) word list even if English is absent
from your language list. With **Swipe typing** on, swipe English words
directly into the field. **Typing suggestions** works independently. These
use the usual English rules for spacing, alternatives and learning. The
same applies to Korean 한/영 and the English modes of the integrated
Japanese layouts. Returning to Chinese clears English alternatives and
pending spaces. Pinyin swipes then produce Chinese candidates again.

For a single English word in Pinyin, Enter still types the letters as written.

Pinyin and Zhuyin keep a bounded preedit, sending its front ahead at the
limit; Cangjie and Quick use the retained-text bound above.
Korean's only waits while the app can't take its syllables.
Shortcuts and navigation that leave composition commit first; if output refuses
the composition before admission, the preedit stays visible and the forwarding
action is blocked. An admitted long batch uses the output retry behavior above.
The toolbar's language button commits the current reading before switching;
if the field refuses it, the reading and language stay. With
[Remember last language](configuration.md#additional-languages) enabled, Pinyin
and Zhuyin become the startup choice once their model loads successfully.
Applying a different profile in Settings, closing the keyboard or hiding the
standalone keyboard discards unfinished input. In [hosted mode](integration.md#presentation),
hiding pauses ranking and preserves the reading for the same field. Changing
fields discards it. Moving, resizing, pinning and recentring the panel, and
opening Settings, keep the reading. A held Backspace repeats on the preedit after 0.5 s, every 40 ms. With Chinese it stops once the preedit is empty; the press stays local, so it never goes on to delete the target's text. Korean's goes on, as on a PC: at the open syllable's end it pauses for a fresh 0.5 s, then deletes in the field every 40 ms until you let go. Other composition keys do not repeat.

Chinese phonetic conversion uses the bundled offline models.
Korean uses the Frame's libhangul. Engines load only while their language is
selected or added. Missing libraries or data disable that composition profile,
not the whole keyboard. No IBus daemon configuration, system language setting,
clipboard access or network service is used. Chinese learning stays in the
keyboard's own profile, as described below; libhangul keeps no typing history.
A build without an engine rejects its profile on Apply while retaining the
previous profile. A saved unsupported composition profile falls back to English
at launch with an error message.

### Chinese engines

Adding Pinyin or Zhuyin to **Additional languages** leaves its model on
disk until you switch to it. You can start typing immediately. The keyboard
keeps the reading and waits for the model before acting on a choice or
confirmation. Changing fields cancels unfinished input.

A model stays available for five minutes after use, including after a
language switch or hiding the keyboard. A visible unfinished reading keeps
its model available. After a longer break, the model loads again in the
background. Hiding a hosted keyboard can preserve the reading for the same
field even after the model leaves memory.

Removing a method and applying the change releases its model without the
five-minute wait. Traditional Pinyin and Zhuyin can still share the weights
while either method is using them. Removing a layout keeps your learned words.

Full Keyboard ships both Q8_0 model packs in the keyboard bundle. The [official build](building.md#offline-chinese-models) includes the license and notices beside the weights in each model directory. Simplified Pinyin uses `zh-cn-15m` with its toneless Pinyin and pronunciation tables. Traditional Pinyin and Zhuyin share the adapted `zh-tw-15m` model and its Taiwan reading table. Zhuyin uses the tones you type. Traditional Pinyin considers the possible tones for each Pinyin syllable. An apostrophe fixes a syllable boundary, as in `xi'an`. The model ranks conversions using the reading and preceding text delivered to the current field.

The row starts with up to five choices. If the first choices take longer
than 200 ms, a ring appears in the candidate row with 转换中 or 轉換中
when space permits. It clears when the choices arrive or you cancel.
Tap ∨ to request up to 50 in total. The first choices stay available while
the rest load. Closing the list returns to the first five.

In either Pinyin method you can also keep the keyboard visible and page
through the choices with `=` and `-`. Each page starts its numbering at 1.
For example, type `shi`, then press `=` and `1` to choose the sixth entry.
The keyboard waits for the requested page before acting on the number.
Once you have pressed a number or Space to select from the next page,
the keyboard ignores taps on the previous row while that choice is pending.

The keyboard learns confirmed selections when the whole commit reaches its original field. Learning is disabled in previews, fields marked as password, PIN or terminal, and recognized desktop terminals. **Clear learned words** clears Chinese learning. Upgrading leaves earlier engines' learning files in the configuration folder. The new models start their own history. A choice made under a terminal hint stays excluded from learning if the hint changes while the choice is waiting for conversion.

In Zhuyin, learning applies separately to each selected group. For example,
if a terminal field switches to ordinary text, confirming the same character
again keeps it private. Choosing a different character can teach the new
choice once the field accepts it.

#### Shortcuts and mistaps in Pinyin

In either Pinyin mode, try the first letter of each syllable (简拼) or mix
initials and whole syllables (混拼). The offline list covers common messages
and game chat. Full Pinyin still works for other phrases.

| Keys | Suggested text |
| --- | --- |
| `nh`, `nih`, `nhao` | 你好 |
| `dwyx`, `dengwyx` | 等我一下 |
| `nzne` | 你在哪儿 / 你在哪兒 |
| `zlyj` | 再来一局 / 再來一局 |
| `kmlm` | 开麦了吗 / 開麥了嗎 |

An initial can also be a complete sound. If the full reading works, its
first choice keeps priority over a shortcut. When a key misses by one
adjacent letter, look for the correction in the row. For example, tap
你好 after `nihap`. The keyboard only suggests this for listed phrases
of four or more keys when part of the spelling cannot be converted.
An apostrophe specifies an exact boundary and turns off both shortcuts
and mistap suggestions. Enter still types the raw letters.

Choosing a shortcut or mistap suggestion uses the entire spelling. To edit
one syllable or specify a tone, use full spelling. These shortcuts and
mistaps do not create new learned spellings.

In both Pinyin modes and Zhuyin, the row can offer a game-chat alternative
such as 開麥了嗎 alongside 開賣了嗎. Earlier text like 隊友語音 can promote
the microphone reading. This uses the preceding text already available
to the keyboard. A fully visible, unexpanded row tolerates laser movement
inside the original choice. Leave that choice to cancel the tap.

#### Correcting a character or word in either Pinyin method

While the spelling is still open, press **Left** to start at the last character
or **Right** to start at the first. **Home** and **End** go to either end.
The reading line shows the conversion and highlights the part you can replace.
Move with the arrows or hold **Shift** while moving to select several characters.
The candidate row now offers replacements just for that part. Tap ∨ for up
to 50 choices. Already delivered text must be edited in the receiving app.

Tap a replacement, press its number or use **Space**. The surrounding characters
and any incomplete spelling stay in place. Move again to fix another part.
**Space** on the resulting whole phrase confirms it. **Enter** in correction
mode sends the displayed conversion. **Esc** or **Backspace** leaves the
selection, returning first to any previous corrections and then to the
original spelling. Ordinary Enter still sends the unconverted letters.

For example, type `zhiming`, press Home and choose 志, then press Right
and choose 明. Confirm 志明 as one phrase to teach that spelling when
learning is allowed. The keyboard can recall a dictionary-compatible
correction of 2–12 Han characters even if it was missing from the expanded
list. Separate commits are never automatically joined into a learned name.

#### Correcting a tone in Traditional Pinyin

Consecutive apostrophes count as one syllable boundary. For example,
`mai''mai` keeps both apostrophes and can show `mai''mǎi` when you choose
the third tone for the second syllable.

Type the spelling as usual and open the candidate list with ∨. When two choices differ at a syllable with distinct tones, the keyboard highlights that syllable and offers numbered tone buttons above the list. Choose 1 through 4 for a marked tone or 5 for the neutral tone. A disabled tone has no matching choice. Matching conversions move to the front. The reset arrow restores the previous order. Closing the list keeps the correction until you edit the reading. The number keys still select candidates. Outside segment correction, Enter sends the letters you typed.

#### Personal vocabulary in Traditional Pinyin and Zhuyin

When the keyboard can identify an application, confirmed selections are learned separately for that application. Unidentified targets use the shared history. Previously learned names and phrases can appear inside a longer conversion in the second slot. Personal suggestions must match the typed reading. A previously chosen conversion for the exact reading can still become the first choice.

To add or remove words yourself, edit `chinese-vocabulary.tsv` in the keyboard's configuration folder (normally `~/.config/framekeyboard`). Save as UTF-8 and restart the keyboard. Each line contains the method, reading and text separated by **tabs**. For example, these lines add the same name in both methods.

```tsv
chinese-pinyin-traditional	zhiming	志明
chinese-zhuyin	ㄓˋ ㄇㄧㄥˊ	志明
```

Use lowercase toneless letters for Pinyin and separate Zhuyin syllables with spaces. Entries must match the dictionary and contain 1–12 Han characters. Single-character entries apply only to standalone readings. The file may contain up to 512 lines and 128 KiB. Blank lines and lines beginning with `#` are ignored. The keyboard never writes this file. **Clear learned words** leaves your manual entries intact.

Automated tests cover profile legends, sample letters, AltGr levels and dead
keys of every national keymap, Chinese script conversion/candidates,
Korean syllables/editing, and commit ordering. A dedicated receiver checks Unicode
transport separately from composition. Fluent-speaker review and per-application
acceptance are still needed; passing a local conversion test does not establish
that every browser or desktop session accepts it.
