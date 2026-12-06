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
