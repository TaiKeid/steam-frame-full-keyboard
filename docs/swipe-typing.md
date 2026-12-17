# Swipe typing plan

Status: released in 0.9.0 for English (US, UK), German, French, Spanish, Italian, Brazilian Portuguese, Ukrainian, Russian and Chinese Pinyin; Polish, Dutch and Swedish followed in 0.11.0, and [25 more languages](#added-languages-2026-11-08), [Arabic and Hebrew](#arabic-and-hebrew-2026-11-08) among them, in 0.17.0. Native romaji and Hangul swiping were dropped (see [milestones](#milestones)). The English modes on Chinese, integrated Japanese and Korean keyboards use the English (US) list. Feasibility was checked the same day; see [results](#feasibility-results). Mark milestone checkboxes only after their acceptance conditions pass. User-facing behavior is described in [configuration](configuration.md#swipe-typing).

Swipe typing lets a user hold the trigger, trace a word across the letter keys and release. The keyboard decodes the path into a word and alternatives. Tapping keeps working exactly as before.

## Decisions

- **Decoder:** FUTO Swipe encoder (`honorable_sturgeon`, 635K parameters, ExecuTorch `.pte`) plus our own trie-constrained CTC beam search. Its key layout is supplied at runtime, so it works with file-defined layouts. FUTO's `swipe-library` is GPL-3 and is not used or copied; preprocessing and search follow the published technical report.
- **Notice:** the weights license requires a visible end-user notice. Settings shows "Powered by FUTO Swipe" as a second line under the Swipe typing label, whether swipe is on or off. Ship FUTO's `LICENSE.md` beside the model. The FUTO name is used for nothing else.
- **Setting:** a Swipe typing checkbox in the Languages and Layouts card, beside the Layout and Language dropdowns. It is saved as the optional global boolean `swipe_typing` and defaults to false. Apply and save activates it; Back discards it. Turning it off frees the swipe model; the toolbar switch keeps the model loaded, so switching back on is quick.
- **Toolbar button:** with the setting on, the toolbar gains a switch of its own, saved as `swipe_switch`, which turns swiping on and off without changing the setting. See [configuration](configuration.md#swipe-typing) for its states.
- **Dictation editor:** swiping also works in the editor while it can be typed in. Words join at the cursor, and an alternative replaces only that word.
- **Unsupported languages:** the checkbox is disabled (drawn with the theme's disabled color, not clickable) whenever neither the language selected in the dropdown nor an additional one offers swipe support in any of its modes, or the swipe engine module or their word lists are unavailable. Like Start with SteamOS, the saved choice is kept while disabled, but swipe is active only when the saved boolean is true and the active language supports it. Switching to an additional language without swipe support turns swipe off for that language without changing the saved value.
- **Privacy:** the decoder learns nothing; [typing suggestions](configuration.md#typing-suggestions) count a swiped word as typed. The decoder keeps no history of paths or decoded words. The development trace recorder only records prompted test phrases.

## Interaction model

1. **Tap or swipe.** With swipe disabled, keys keep sending on press, exactly as today. For now, with swipe enabled and a swipe-capable language active, a letter key's text is sent on release instead of on press. A press becomes a swipe once the pointer is more than a third of a key width outside the start key and at least half a key width from where it pressed, so a trembling laser near a key's edge still taps. Each letter reaches halfway into the gaps beside it, so a swipe can also start between two letters; a tap there types nothing unless **Extended key collision** gives the gap to the nearer key ([configuration](configuration.md#extended-key-collision)). The number row takes no part in swipes and types on press. Non-letter keys, modifiers, shortcuts and Settings are unchanged. Letters do not repeat while swipe typing is active. The owner considers send-on-release unsuitable for normal typing, so this is temporary; see the open issue below.
2. **Capture.** `App::move` already receives OpenVR `MouseMove` events while the trigger is held. A `SwipeTracker` stores time-stamped case coordinates for the owning pointer. One swipe is active at a time; a second controller's press cancels nothing and is ignored for swiping.
3. **Decode.** On release, decoding runs on a worker thread, never on the VR loop: resample to 60 Hz and then 64 points, normalise to the letter block, encoder, beam search, rescoring.
4. **Commit.** Releasing the trigger types the best word. A Pinyin swipe adds a reading to the composer.
5. **Shift and Caps.** A latched Shift capitalises the first letter; Caps Lock or a locked Shift uppercases the word, with Turkish and Azerbaijani i capitalised to İ, as is a word a shell asks to capitalise. Otherwise the word list's own capitalisation is used, so German nouns stay capitalised.
6. **Auto-space.** A space goes before a swiped word when the previous action was a swiped word. With the **Auto-space** switch, on by default, a swiped word also follows a typed character that ends a word with a space, and a typed character that starts a word follows a swiped word with one; other punctuation follows a swiped word directly. With **Delete word on Backspace**, also on by default, a tap on Backspace right after a swipe deletes the whole word. Holding Backspace continues deleting individual characters after a half-second pause. See [configuration](configuration.md#swipe-typing).
7. **Cancellation.** Hide, drag, recentre, target change, profile change and shutdown discard an unfinished swipe and any pending alternatives. A laser leaving the panel keeps the alternatives and the next word's space while its trigger rests; a pull off the keys, the other hand taking the laser, or an unreadable trigger counts as leaving, and a word still decoding then is discarded rather than typed at a cursor that may have moved. When the other hand takes the laser to press the keyboard, or pressed it since, any key or button, the cursor stays: the alternatives go, but the word being typed, the next word's space and a word still decoding stay. A pull is a click and ends them all. Lost tracking cancels a swipe like a held key. They release nothing extra, because a swipe holds no backend key.

### How a swiped word reaches the field

The top word goes through the usual text output. While its alternatives are visible, choosing one replaces that word in its original destination. A trigger pull outside the keyboard clears the offer because it may move the cursor. A word still being decoded is discarded if its destination changes.

Chinese Pinyin always uses the composer preedit, because the result is a reading for character conversion.

### Open issue: tap timing with swipe enabled

Sending on release is the interim behavior while swipe is enabled, but it won't work for normal typing. The owner has further ideas, which are pending. The final design must keep press-time typing for taps while still letting a press start a swipe. Don't build anything in M1 that can only work with release-time text.

## Architecture

| Piece | Responsibility | Notes |
| --- | --- | --- |
| `SwipeTracker` | Per-pointer path capture, tap/swipe classification and cancellation | Host-testable; no model needed |
| `SwipeLayout` | Swipe key centers from layout geometry and the keymap's level-1 letters; accent folding | Derived per active layout/language pair |
| `SwipeLexicon` | Word list loading, collapsed key path trie, frequencies | File-based; user overrides by ID |
| `SwipeDecoder` | Interface: path → ranked words | FUTO implementation behind it; a stub decoder for tests |
| Swipe engine module | ExecuTorch, XNNPACK and the model, loaded on demand with `dlopen` | Same pattern as the CJK engine adapters. Missing module disables swipe only. |
| App integration | Deferred letter text, commit or preedit, candidate row, Settings notice | Rendering stays free of input delivery |

The language profile gains an optional `swipe` object, for example `{"lexicon": "en-us"}`, and `"replace"` respells a shared word list, as Swiss German turns ß into ss. A profile without it doesn't offer swipe. Swipe support for a language means: a word list, measured accuracy and on-device acceptance. Relabelled keys alone don't count.

### Data files

- Model: `share/framekeyboard/swipe/futo-swipe/model_fp32.pte` (2.65 MB, SHA-256 `725242ba…fbaf`), with FUTO's `LICENSE.md` and a provenance file. Keep the original `.pte`; converting the weights would make them a modified Derivative Model with extra notice duties.
- Word lists: `share/framekeyboard/swipe/lexicons/<id>.tsv` with `word<TAB>frequency`, plus user overrides under `~/.config/framekeyboard/swipe/lexicons/`. Size target is about 100k entries per language (50k for the languages added from 2026-11-08), loaded lazily and bounded.
- Scoring constants: in the lexicon file header or a small JSON file, tuned per language on held-out data.

### Build

- ExecuTorch v1.6.0 (commit `4776f71b6f0daa5dfc7d758d5836fc1cc0d40154`, BSD-3) with XNNPACK. Built from a pinned source by a script into a separate prefix for host and ARM64, then linked statically into the swipe engine module. Builds without that prefix skip the module, as builds without the Chinese engine prefix skip Pinyin and Zhuyin.
- `cmake/steam-frame-aarch64.cmake` must set `CMAKE_ASM_COMPILER`, `CMAKE_ASM_COMPILER_TARGET` and the matching `--gcc-toolchain` flags. Without them, XNNPACK's `.S` kernels are assembled for x86 and the build fails.
- Third-party notices: ExecuTorch, XNNPACK, cpuinfo, pthreadpool and FP16 (BSD); flatbuffers and KleidiAI (Apache-2.0); FUTO Swipe weights (FUTO Model Weights License 1.0); word list attributions.

## Milestones

Status (2026-11-01): M0 to M3, M6 and the Chinese half of M5 are done and shipped. Native Japanese and Korean conversion has no swipe typing, so M4 and the Korean half of M5 were dropped; Japanese has its flick keyboard.

- [x] **M0 Build and runtime.** Toolchain ASM fix; pinned ExecuTorch build script; swipe engine module loading the model; host and ARM64 builds. Acceptance: module loads on Frame, decodes the reference swipe, and absence is handled cleanly.
- [x] **M1 Core path, host-tested.** `SwipeTracker`, deferred letter text, `SwipeLayout`, lexicon trie, C++ beam search, decoder interface, cancellation. Acceptance: host tests for tap/swipe classification, every cancel path, folding, collapsed paths and decoding of fixed traces.
- [x] **M2 English end-to-end.** Languages and Layouts checkbox with the support-based disabled state and the notice, candidate row, chosen commit option, desktop-preview mouse swiping, development trace recorder. Acceptance: on-device prompted-phrase test with a dedicated receiver, latency under one frame on the VR loop, and the user's in-headset judgement.
- [x] **M3 German and Spanish.** Word lists with case, ä/ö/ü/ß and ñ/ç keys, accent folding for dead-key letters, per-language scoring tuned on FUTO swipe-5 data. Acceptance: held-out accuracy no worse than the feasibility numbers, plus in-headset phrases.
- **M4 Japanese romaji (dropped; Japanese uses its flick keyboard).** Reading word list from Mozc OSS data, romaji paths generated by reversing `roman_table()` in `src/japanese.cpp`. The decoded reading goes to `JapaneseComposer::kana()`, then the existing Anthy conversion. Clean fragments out of the readings. Acceptance: synthetic and recorded tests, plus fluent-speaker review.
- [x] **M5 Korean and Chinese (Chinese only; Korean dropped).** Korean: jamo paths on two-set keys, Shift jamo folded, syllables composed for output. Chinese: pinyin word paths, decoded pinyin fed to `CjkComposer` for character candidates. Each needs a word list source, accuracy measurement and fluent review.
- [x] **M6 Remaining profiles.** French, Italian, Portuguese, Ukrainian; Russian last.

## Added languages (2026-10-23)

- Word lists: HeliBoard/Leipzig CC BY lists for English UK, French, Italian, Ukrainian and Russian; Brazilian Portuguese built from Leipzig `por-br_newscrawl_2011_1M` (HeliBoard's Brazilian list has no stated license); Chinese as toneless Pinyin from jieba (MIT) and pypinyin (MIT).
- French on real FUTO AZERTY swipes, top-1: accent keys only 72.0%, plain letters only 78.7%, both accepted 77.8%. Number-row accent keys therefore accept both paths; accents inside the letter rows keep their own key.
- Since 2026-11-06 the number row has no swipe keys at all, as on a phone: its letters (AZERTY é è ç à, Italian ì, German ß, Russian ё) are swiped on the plain letter, the path that scored best above. Accents inside the letter rows keep their own key.
- The normalization frame now spans every letter key in the three main letter rows, found by physical position. German 84.5% top-1 (83.7% with a–z only), Spanish unchanged at 92.5%; it also keeps keys such as Italian à inside the encoder's range, where they no longer mirror onto inner keys.
- Chinese: a swipe decodes toneless Pinyin and types it into the existing composer, which offers characters. Its accuracy is not measured beyond fixed checks; it needs fluent review.
- Not measured on real swipes: English UK, Italian, Brazilian Portuguese, Ukrainian, Russian (FUTO reports 83–86% for Russian on its own setup).
- Spanish "El" (213) outranked "el" (212) in the word list, and the candidate row keeps one case variant, so a swipe mid-sentence typed "El" and never offered "el". The list now folds its sentence-initial capital into "el" with the one-step rule (`--fold-initial-capitals-steps 1`); "él" stays an alternative and names such as "Cruz" stay capitalized.
- English "He", "No" and "So" (American) and "How" and "Our" (British) outranked their lowercase words, as the subtitle counts raised the sentence-initial capital the written list ranked a little higher, so a swipe mid-sentence typed "He". Both English lists now fold a capital at most 26 steps above its lowercase word before the blend (`--fold-written-capitals 26`), when the lowercase word is common in its own right (`--fold-written-floor 80`, `--fold-written-spoken-floor 110`); names such as "John", and rarer ones such as "Wikipedia" whose lowercase twin is noise, stay capitalized. British "Hi" and American "Sir", too far above their lowercase words for that window, are always folded (`--always-fold`).

## Added languages (2026-10-27)

- Polish, Dutch and Swedish, from HeliBoard/Leipzig CC BY lists like the others. Sentence-initial capitals are folded into their lowercase words where both exist (Polish "Po" 199 outranked "po" 183, so a swipe mid-sentence typed "Po"); names stay capitalised.
- An AltGr letter whose plain letter has its own key now folds to that key, as dead-key accents do: Dutch ë is AltGr+R on US international but is swiped through E, and Polish ź through Z instead of AltGr+X. AltGr letters without a plain-letter key (Polish ł) stay on the key that types them.
- Synthetic swipes on the real encoder (minimum-jerk motion, 0.25 key-pitch landing error, 60 ms corner rounding, 300 words from ranks 100–10,000): Polish 95.7% top-1 / 99.7% top-3, Dutch 94.7% / 99.0%, Swedish 94.0% / 99.3%. The same method gives English 95.3%, German 93.0%, Spanish 94.7% and French 94.0%, against 90.3%, 84.5% and 92.5% on real swipes for the first three, so these are comparable with each other, not with real accuracy.
- News-based lists ranked everyday chat words low or missed them: Polish "dziękuję", Dutch "hoi" and "doei", Swedish "godnatt", English "lol". Every list except Chinese is now blended with FrequencyWords subtitle frequencies (OpenSubtitles 2018, CC BY-SA 4.0), which makes those lists CC BY-SA 4.0; sources and method are in `swipe/lexicons/README.md`. "dziękuję" now ranks 245, "спасибо" 99 (was 47,002), German "hallo" 427 (was 71,057).
- Same synthetic method on fixed word sets, old and new list: chat words (subtitle ranks 50–3,000) top-1 rose from 93.0% to 95.7% in English, 83.3% to 90.3% German, 84.3% to 90.3% Spanish, 83.7% to 88.7% French, 85.7% to 94.7% Russian and 78.0% to 88.3% Italian; news words (old list ranks 100–10,000) moved by −1.3 to +0.3 points.
- Swear words rise with the blend (English "fuck" from rank 15,000 to 428), so a misread swipe can produce one more easily. There is no offensive-word filter.

## Added languages (2026-11-08)

- Czech, Slovak, Danish, Norwegian, Finnish, Estonian, Latvian, Lithuanian, Hungarian, Romanian, Croatian, Serbian, Slovenian, Bulgarian, Macedonian, Greek, Turkish, Catalan, Icelandic, Indonesian, Filipino, Vietnamese and Azerbaijani, on every existing profile of each. Albanian and Malay wait for a word list: HeliBoard has none. Sources and build steps are in `swipe/lexicons/README.md`.
- 50,000 words per list, about 0.6 MB (1 MB in Cyrillic and Greek) instead of 1.2–2.2 MB, which roughly halves the loaded list: the suggestion list was measured at 3.2–4.2 MB for 100k words, and the swipe trie is estimated at 4.7–5.9 MB for 50k words against 9.5–12 MB for 100k. Only the active language is loaded, so more languages add no memory.
- Every list's words were checked against its profiles' xkb keymaps with the runtime's letter mapping. Three runtime changes came out of it: đ folds to d like ß to s, as Vietnamese types it on the number row and Croatian QWERTY has no key for it; a letter is decomposed one step at a time so a tone mark keeps ư and ơ on their keys; and I maps to ı where the layout has ı. Left: Bulgarian phonetic types ю on the number row (0.7% of word use can't be swiped) and the traditional phonetic layout ч (6.8%).
- Filipino has 9,863 words and no subtitle blend; Vietnamese 43,806 syllables.
- Synthetic swipes as on 2026-10-27, rebuilt as a C++ evaluator on the runtime decoder (minimum-jerk motion, 0.25 key-pitch landing error, 60 ms corner rounding, 300 words from ranks 100–10,000, seed 1); the same run gives English 94.7%, German 92.3% and Polish 93.7% top-1. Top-1 / top-3:

| Profile | Top-1 | Top-3 | Profile | Top-1 | Top-3 |
| --- | --- | --- | --- | --- | --- |
| cs-cz | 93.0% | 99.3% | sr-rs | 94.0% | 99.0% |
| cs-cz-qwerty | 92.3% | 99.0% | sr-rs-latin | 93.7% | 99.0% |
| sk-sk | 91.7% | 99.0% | sl-si | 93.7% | 99.7% |
| sk-sk-qwerty | 91.0% | 99.3% | bg-bg | 94.3% | 98.7% |
| da-dk | 91.7% | 97.7% | bg-bg-phonetic | 95.3% | 98.7% |
| nb-no | 91.3% | 98.0% | bg-bg-traditional | 93.0% | 98.3% |
| fi-fi | 86.0% | 98.3% | mk-mk | 97.0% | 99.0% |
| et-ee | 89.7% | 97.7% | el-gr | 96.7% | 99.3% |
| lv-lv | 86.3% | 98.3% | tr-tr | 92.7% | 99.3% |
| lt-lt | 92.3% | 99.7% | tr-tr-f | 86.3% | 98.0% |
| hu-hu | 95.3% | 98.3% | ca-es | 87.7% | 98.3% |
| hu-hu-qwerty | 96.3% | 99.7% | is-is | 87.7% | 97.7% |
| ro-ro | 94.7% | 99.3% | id-id | 94.3% | 98.0% |
| hr-hr | 96.7% | 99.3% | fil-ph | 90.0% | 95.3% |
| hr-hr-qwerty | 97.3% | 99.7% | az-az | 95.3% | 99.7% |
| vi-vn | 52.3% | 66.7% | | | |

  Bulgarian phonetic layouts sample only swipeable words, so their numbers leave out the words with ю or ч. Vietnamese swipes base letters only: tones and ă, â, ê, ô are not on letter keys, so up to eight syllables share a path (cảm, cám, cầm, cam, cấm, câm, căm, cẩm), and the alternatives choose among them.
- Not measured: real swipes and in-headset acceptance.

## Arabic and Hebrew (2026-11-08)

- Right-to-left needs nothing of its own: a swipe follows the letters in typing order, word tracking counts Arabic harakat as part of a word, and Pango draws the toolbar's Arabic and Hebrew. Not yet looked at in the headset.
- Coverage of film-subtitle text by the most frequent words, to check that clitics and prefixes don't need longer lists: Hebrew 95.5% at 50k (97.7% at 100k), Arabic 92.3% (95.4%), against Polish 93.9% and Finnish 90.7%. Both stay at 50,000 words.
- Hebrew's 27 letters, finals included, all have letter-row keys. Arabic ذ is alone on the number row and is swiped on د, as đ on d; hamza forms fold to ا by decomposition.
- Synthetic swipes as above: Hebrew 87.7% top-1 / 97.0% top-3, Arabic 78.3% / 93.0%. Paths shared with a commoner word are no more frequent than in English (Arabic 4.4%, English 3.7%); Arabic loses on the layout, where ا and ل are neighbors, so the article ال and لل ("for the"), or the prefixes ب and ي, are one short hop apart. Phone Arabic layouts share that row.
- Arabic lists are Modern Standard Arabic; dialect chat words (عايز, كيفك) are missing.

## Feasibility results

All results were measured on 2026-10-23. Unless noted, they come from host x86_64 runs using ExecuTorch's Python runtime and a simplified Python beam search (width 64, frequency and length terms tuned on English dev swipes). Production numbers will differ.

### Real swipes on Full Keyboard geometry

Real phone swipes from FUTO's MIT-licensed dataset. English uses the swipe-1 test split; German and Spanish come from swipe-5, recorded after the encoder was exported. Each swipe was warped piecewise-affinely from the phone layout's key centers to Full Keyboard's `en-us`/`international` key centers. Tremor adds a smoothed random offset with 120 ms correlation, scaled in key pitches. Word lists: wordfreq top 100k (test only); target words not in the list were added, as in FUTO's paper. 600 swipes per language.

| Language | Phone layout | Full Keyboard | + tremor 0.08 | + tremor 0.15 | Full Keyboard top-3 / top-5 |
| --- | --- | --- | --- | --- | --- |
| English | 89.8% | 90.3% | 89.3% | 87.5% | 96.7% / 96.8% |
| German | 84.7% | 83.2% | 81.2% | 80.3% | 90.8% / 92.5% |
| Spanish | 92.7% | 92.2% | 92.2% | 91.5% | 96.7% / 98.0% |

Moving swipes onto our geometry costs at most about 1.5 points. FUTO reports 92.9% English top-1 with their full search, so a production search should gain a little.

### Japanese romaji (synthetic)

No real romaji swipes exist. Synthetic paths use minimum-jerk motion between keys, a 60 ms corner-rounding average and a Gaussian landing error per key. A landing error of 0.25 key pitch reproduces the real English result (88.0% synthetic vs 90.3% real) and was used for Japanese. Readings: Mozc OSS dictionary, top 100k readings by cost, written as Hepburn romaji.

| Landing error | English top-1 | Japanese reading top-1 | Japanese top-3 / top-5 |
| --- | --- | --- | --- |
| 0.15 | 94.7% | 87.3% | 97.0% / 98.7% |
| 0.25 (calibrated) | 88.0% | 82.3% | 94.3% / 97.0% |
| 0.25 + tremor 0.15 | 91.3% | 80.7% | 93.7% / 96.0% |

Typical misses are near-identical readings (ずか/づか, きしゃ/こしゃ) and lexicon fragments such as `っし`. Anthy's conversion step and a cleaner reading list should absorb part of this. 21 of 100k readings exceed the 31-key path limit of the 32-step output.

### Frame runtime

ExecuTorch 1.5.1 with XNNPACK cross-built for ARM64 once the ASM target was set. A small Module API benchmark (5.7 MB unstripped, only system library dependencies) ran from a temporary directory on Frame, which was removed afterwards:

| Core | Encoder p50 | p90 | Model load |
| --- | --- | --- | --- |
| Cortex-A720 (cpu7) | 1.34 ms | 1.37 ms | 5.3 ms |
| Cortex-A520 (cpu0) | 8.03 ms | 8.35 ms | 9.1 ms |

The reference swipe decoded correctly on Frame; peak resident memory was 10.7 MB. The beam search is not yet measured in C++; the Python version took 10–17 ms per word on the host.

### Word lists

| Language | Candidate source | License | Notes |
| --- | --- | --- | --- |
| English, German, Spanish | HeliBoard `aosp-dictionaries` experimental/main lists built from Leipzig Wortschatz | CC BY 4.0 | Case preserved (`Straße`, `Haus`); frequencies 0–255 |
| Japanese | Mozc `dictionary_oss` readings and costs | IPAdic/ICOT terms, BSD-style with notice | Needs a fragment filter |
| Korean, Chinese | Not chosen | — | M5 |
| Testing only | wordfreq | Data CC BY-SA 4.0 | Lowercases everything, so unsuitable for German shipping |

## Risks and unknowns

- **No real laser swipes yet.** Tremor and landing error are simulated. M2's recorded phrases are the first real test; stop or retune if in-headset accuracy is well below these numbers.
- **German is the weakest tier-one language** (about 83%). Long compounds and capitalised duplicates need per-language tuning.
- **Japanese is a new pipeline.** Only synthetic evidence exists, and fluent review is required.
- **Little-core scheduling.** About 8 ms on an A520 is still below one 90 Hz frame, but decoding must stay off the VR thread.
- **Build host dependencies.** The ExecuTorch configure step used a Python environment with PyTorch for kernel code generation. Confirm the minimal requirements before writing the build script.
- **Package size.** About 2.6 MB for the model, a few MB for the static engine, and roughly 1–2 MB per compressed word list.
