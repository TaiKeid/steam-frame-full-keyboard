# Japanese word list

`words.tsv` holds the 20,000 commonest Japanese words with an all-hiragana
reading, as `reading<TAB>word<TAB>cost` (lower is commoner), sorted by reading
and then cost. Japanese input completes a partly typed reading to them
(docs/japanese.md, Prediction): おめでと offers おめでとう and おめでとうございます.

The list is derived from Mozc's open-source dictionary,
`src/data/dictionary_oss/` of https://github.com/google/mozc at commit
`0066d6ddd63723c814b795ca0ff950b32224b8dc`. Only dictionary forms of nouns,
verbs, adjectives, adverbs, interjections, adnominals and conjunctions are
kept, pronouns among them: no proper nouns, particles, affixes, inflected stems,
compounds Mozc built from another word (顔全体, 今日の給食), words written in
Latin letters or digits, or Mozc's own suggestion filter. Mozc is
under the BSD 3-Clause license; its dictionary data is derived from IPAdic
(and ICOT Free Software) and the public-domain Okinawa dictionary. All their
notices are in `third_party/mozc/LICENSE`.

Rebuild it from those files with:

```sh
python3 -I tools/build_japanese_words.py <mozc>/src/data/dictionary_oss japanese/words.tsv --count 20000
```

| Source file | SHA-256 |
| --- | --- |
| `dictionary00.txt` | `5b81c3daccdb4cd61606d61f136ed1f553df64ffde3f3ebcb586e389fb298f83` |
| `dictionary01.txt` | `1cc98c17fb138adacfa380074519923b3509fa6b153eb2bb71ca0889e090c80a` |
| `dictionary02.txt` | `5541d559213a80dfd63c81b1e6976f20d5321342103cdb1e3b8aeb727fb4f99f` |
| `dictionary03.txt` | `2f40116c3fc09edea0989f2856f556a34d25f1cc239b56e7243e175c30290a8f` |
| `dictionary04.txt` | `1b08889c527afc3dad403f89452d1fc60187fed8131eb1101ffadb0ecb82bc9a` |
| `dictionary05.txt` | `614b4b8246173e68d80bfaae897dfb4990eac3ee9c8bb2eedc3c1f2a3d681d00` |
| `dictionary06.txt` | `f22dd6184e46e49ec302b42746626af3d4e0ecd269b3b96316e57343af777c34` |
| `dictionary07.txt` | `d05ecfb3d4e4ae721637dba56ff63057255ebb8e350b0e2996796df9323a5755` |
| `dictionary08.txt` | `b5446c22b68efed2f8b070abd8b127d352a74c21398e59ab40dbf5b4f8ae8906` |
| `dictionary09.txt` | `1258bf824c44186917a6501884f336b7c04aad1983e7d7e60573800ef39aa886` |
| `id.def` | `07a05a268c3783b7e02b36e4aa591555a2dd19a1f3c93891576740761c154f2d` |
| `suggestion_filter.txt` | `2c8fccb65be739cadfa3524921584e84914c96b9977bd1d42834d79700eaa6b5` |

## Kaomoji

`kaomoji.tsv` lists 442 kaomoji under their readings, as
`reading<TAB>kaomoji<TAB>order`, and every one of them under かお and かおもじ.
Live candidates offer all of the reading's, after its emoji. They come from Mozc's `src/data/emoticon/` at the same commit,
under Mozc's BSD 3-Clause license (`third_party/mozc/LICENSE`); a kaomoji in both
of its files keeps its first place and the readings of both. Rebuild it with:

```sh
python3 -I tools/build_japanese_kaomoji.py <mozc>/src/data/emoticon japanese/kaomoji.tsv
```

| Source file | SHA-256 |
| --- | --- |
| `emoticon.tsv` | `366558b380bef07dda26822c9100d1efabee539f7961b2c6363d4614c4a762c4` |
| `categorized.tsv` | `4497c16a706de418b05e73eaddbce13e5d3390e7c2de71200b28c0c97ae5c4fc` |

## Preferred conversions

`preferred.tsv` holds the usual conversions of about 460 common chat phrases,
short words and word forms, as `reading<TAB>phrase<TAB>0` sorted by reading:
いきます 行きます, ありがとう ありがとう, ここ ここ (not 個々). An entry marked
〜 and a particle, such as 〜があう 〜が合う, only gives a word's form after a
segment ending in that particle. It is Full
Keyboard's own, under the project's license.

`mozc-words.tsv` lists words, as `reading<TAB>word` sorted by reading, that Full Keyboard gives its Mozc as a user dictionary (docs/japanese.md, Mozc): chat words Mozc's dictionary lacks or reads formally. Each is a noun to Mozc. It is written by hand.
