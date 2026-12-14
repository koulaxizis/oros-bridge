# Third-party code in orOS Bridge

Fetched at build time by CMake, pinned to a release, all MIT or more open:

| Library | Version | Licence | Use |
|---|---|---|---|
| [VST 3 SDK](https://github.com/steinbergmedia/vst3sdk) (Steinberg Media Technologies GmbH) | 3.8.1 build 84 | MIT | hosting VST 3 plugins (`base`, `pluginterfaces`, `public.sdk` hosting) |
| [CLAP](https://github.com/free-audio/clap) (Alexandre Bique and contributors) | 1.2.9 | MIT | hosting CLAP plugins (headers only) |
| [JSON for Modern C++](https://github.com/nlohmann/json) (Niels Lohmann) | 3.11.3 | MIT | the protocol's JSON |
| [miniaudio](https://github.com/mackron/miniaudio) (David Reid) | 0.11.25 | public domain (Unlicense) or MIT No Attribution | the sound card: WASAPI, JACK, PulseAudio/PipeWire, ALSA |

## Sound with AI: downloaded only when you install it (0.16.0)

Not in the bridge or its downloads; the built-in installer fetches these at
the pinned versions in `res/ace_manifest.json` when a paired page asks:

| Software | Version | Licence |
|---|---|---|
| [uv](https://github.com/astral-sh/uv) (Astral) | 0.13.15 | MIT or Apache-2.0 |
| [ACE-Step 1.5](https://github.com/ace-step/ACE-Step-1.5) (ACE-Step) | commit ca1e85f | MIT |
| ACE-Step 1.5 models (`ACE-Music/Ace-Step1.5`, `acestep-v15-base`, `acestep-5Hz-lm-0.6B` on Hugging Face) | fixed revisions | MIT (the parts built on Qwen3, such as Qwen3-Embedding-0.6B and the language models, come from Apache-2.0 originals) |
| ACE-Step's Python packages (PyTorch and others, as its `uv.lock` names them) | as locked | their own licences |

## Scanners: system libraries, not bundled

On Windows the bridge uses WIA 2.0, which is part of Windows. On Linux it
loads the system's SANE library (`libsane.so.1`, GPL-2.0-or-later with the
SANE exception that lets any program use it) at run time, only if it is
installed; no SANE code or header is in the bridge or its downloads. The few
SANE types it needs are written from the public SANE standard.

## The ASIO® module (`oros-bridge-asio.dll`, Windows, GPLv3)

<img src="asio/logo/asio-compatible-bw.svg" alt="ASIO Compatible" height="72">

| Library | Version | Licence | Use |
|---|---|---|---|
| [ASIO SDK](https://www.steinberg.net/developers/) (Steinberg Media Technologies GmbH) | 2.3.4 (2025-10-15) | GPLv3 (dual licence; used under its GPLv3 option) | ASIO drivers (`common/asio.cpp`, `host/asiodrivers.cpp`, `host/pc/asiolist.cpp`) |

It is a separate library under the GPLv3 ([asio/LICENSE](asio/LICENSE)),
loaded by the bridge only when it lies beside the exe, and also uses JSON for
Modern C++ (MIT). The bridge itself stays MIT and contains no ASIO SDK code.
The ASIO Compatible Logo in [asio/logo/](asio/logo/) is Steinberg's, unaltered,
shown as the SDK's usage guidelines ask wherever ASIO is named.
ASIO is a registered trademark of Steinberg Media Technologies GmbH.

VST is a registered trademark of Steinberg Media Technologies GmbH. orOS Bridge
is not made or endorsed by Steinberg. The plugins people load are their own and
keep their own licences; the bridge ships none.
