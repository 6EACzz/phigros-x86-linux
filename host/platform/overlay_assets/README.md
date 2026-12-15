# overlay_assets

`NotoSansCJK-Regular.ttc` is **Noto Sans CJK**, © 2014-2021 Adobe
(http://www.adobe.com/), licensed under the **SIL Open Font License 1.1**
(http://scripts.sil.org/OFL). It is the font the Tab launcher panel renders its
Chinese labels with, so the game can start with a readable menu instead of
tofu boxes.

It is stored through Git LFS because it is 19 MB and never changes. To fetch it
after a clone:

    git lfs install
    git lfs pull

Without it the panel still opens — it degrades to a text-less menu rather than
refusing to start the game.

`Saira-Regular.ttf` is **Saira** (http://www.google.com/fonts/specimen/Saira),
licensed under the **SIL Open Font License 1.1** (see `Saira-OFL.txt`). It is the
face the in-game accuracy readout uses, so the number matches the game's own
typographic style instead of falling back to the CJK UI face. Like the Noto TTC
it is optional: if it is missing the readout falls back to the primary font.

Unlike the Noto TTC this one is small enough (70 KB) to keep as a plain file, so
it needs no LFS.
