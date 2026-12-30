# Building Muse AI

The Muse AI app (`main/apps/desk/muse_ai/`, id 43) compiles parts of Meta's
[Muse Gadget SDK](https://github.com/meta/muse-gadget-sdk) from a sibling checkout.

1. Check out this repository inside an `esp-mosaico-vibe` workspace as `projects/mosaico-idea-pocket`.
2. Check out branch `feat/muse-ai` of <https://github.com/trinhhaox/mosaico-idea-sdk> as
   `mosaico-idea-sdk` in the workspace root. It turns XiaoZhi's voice off when Muse AI is on.
3. Run `tools/fetch_muse_sdk.sh` to fetch the pinned Muse SDK into `projects/muse_ai/sdk`.
   It also applies `tools/patches/muse-gadget-sdk-*.patch`. If you fetched the SDK before those
   patches existed, apply them once with `git apply` inside `projects/muse_ai/sdk`: without the
   player stack fix, the board can restart while Muse speaks.
4. Build as usual with `tools/pocket.py build`.

## SDK token

Builds hold no Muse SDK token. Each owner adds their own on the board: **Muse AI > gear > Muse Cloud**
shows a QR code for a page served on the local network. The token is kept in NVS.

`-DPOCKET_MUSE_EMBED_SDK_TOKEN=ON` builds in the token from
`~/.config/muse-gadgets/sdkconfig.sdk_token`. Use it only for your own board and never share that
image: Meta's [token terms](https://gadgets.muse.ai/sdk-terms) forbid it in anything listed publicly.

## Limits

- The internal RAM budget in `product.json` is 315,392 bytes, above upstream's 294,912. The current
  build uses about 308,800.
- Flash is not encrypted, so the token and Muse session can be read by someone holding the board.

## Release package

`mosaico-ideas.json` describes the separate community listing, not the official Mosaico Pocket one.
Build it with `tools/pocket.py check`, then `python mosaico.py project package`.
The packager's Python needs `mosaico-tools/requirements-ideas.txt`. If you change the device text, regenerate
the font subset `device/NotoSansSC-Muse.otf` so it covers every character.
