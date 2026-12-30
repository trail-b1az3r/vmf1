#!/usr/bin/env python3
"""Adds VMF1, ANCLE and ANLE support to an FFmpeg source tree (tested with FFmpeg 9.1).

    python3 ffmpeg/apply.py /path/to/ffmpeg

Copies the new files from ffmpeg/files/ and registers them in configure, the Makefiles,
allcodecs.c, allformats.c, codec_id.h and codec_desc.c. Running it twice changes nothing.
"""
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MARK = "VMF1/ANCLE/ANLE"


def edit(path: Path, anchor: str, insert: str, after=True, once_key=None):
    s = path.read_text()
    key = once_key or insert.strip().splitlines()[0]
    if key in s:
        return
    i = s.find(anchor)
    if i < 0:
        sys.exit(f"{path}: anchor not found: {anchor!r}")
    if after:
        i += len(anchor)
    path.write_text(s[:i] + insert + s[i:])


def block_end(s: str, start: str) -> str:
    """Returns the text from `start` to the end of its codec descriptor block."""
    i = s.find(start)
    if i < 0:
        sys.exit(f"codec_desc.c: {start!r} not found")
    j = s.find("    },\n", i)
    return s[i:j + len("    },\n")]


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    root = Path(sys.argv[1]).resolve()
    if not (root / "libavformat" / "allformats.c").exists():
        sys.exit(f"{root} is not an FFmpeg source tree")

    for f in sorted([*(HERE / "files").rglob("*.c"), *(HERE / "files").rglob("*.h")]):
        dst = root / f.relative_to(HERE / "files")
        shutil.copyfile(f, dst)
        print("copied", dst.relative_to(root))

    # ---- codec ids and descriptors
    cid = root / "libavcodec" / "codec_id.h"
    edit(cid, "    AV_CODEC_ID_IMM6,\n", "    AV_CODEC_ID_AV2,\n")
    edit(cid, "    AV_CODEC_ID_APPLE_APAC,\n", "    AV_CODEC_ID_ANCLE,\n    AV_CODEC_ID_ANLE,\n")

    desc = root / "libavcodec" / "codec_desc.c"
    s = desc.read_text()
    edit(desc, block_end(s, ".id        = AV_CODEC_ID_IMM6,"), """    {
        .id        = AV_CODEC_ID_AV2,
        .type      = AVMEDIA_TYPE_VIDEO,
        .name      = "av2",
        .long_name = NULL_IF_CONFIG_SMALL("Alliance for Open Media AV2"),
        .props     = AV_CODEC_PROP_LOSSY | AV_CODEC_PROP_REORDER,
    },
""", once_key="AV_CODEC_ID_AV2,\n        .type")
    s = desc.read_text()
    edit(desc, block_end(s, ".id        = AV_CODEC_ID_APPLE_APAC,"), """    {
        .id        = AV_CODEC_ID_ANCLE,
        .type      = AVMEDIA_TYPE_AUDIO,
        .name      = "ancle",
        .long_name = NULL_IF_CONFIG_SMALL("ANCLE (Advanced Neural Compression Lossy Encoder)"),
        .props     = AV_CODEC_PROP_LOSSY,
    },
    {
        .id        = AV_CODEC_ID_ANLE,
        .type      = AVMEDIA_TYPE_AUDIO,
        .name      = "anle",
        .long_name = NULL_IF_CONFIG_SMALL("ANLE (Advanced Next Lossless Encoder)"),
        .props     = AV_CODEC_PROP_INTRA_ONLY | AV_CODEC_PROP_LOSSLESS | AV_CODEC_PROP_LOSSY,
    },
""", once_key="AV_CODEC_ID_ANCLE,\n        .type")

    # ---- codecs
    edit(root / "libavcodec" / "allcodecs.c", "extern const FFCodec ff_libopus_decoder;\n",
         "extern const FFCodec ff_libancle_encoder;\nextern const FFCodec ff_libancle_decoder;\n"
         "extern const FFCodec ff_libanle_encoder;\nextern const FFCodec ff_libanle_decoder;\n")
    edit(root / "libavcodec" / "Makefile", "OBJS-$(CONFIG_LIBOPUS_DECODER)",
         "OBJS-$(CONFIG_LIBANCLE_DECODER)           += libancledec.o\n"
         "OBJS-$(CONFIG_LIBANCLE_ENCODER)           += libancleenc.o\n"
         "OBJS-$(CONFIG_LIBANLE_DECODER)            += libanledec.o\n"
         "OBJS-$(CONFIG_LIBANLE_ENCODER)            += libanleenc.o\n", after=False)

    # ---- formats
    edit(root / "libavformat" / "allformats.c", "extern const FFOutputFormat ff_flac_muxer;\n",
         "extern const FFInputFormat  ff_ancl_demuxer;\nextern const FFOutputFormat ff_ancl_muxer;\n"
         "extern const FFInputFormat  ff_anne_demuxer;\nextern const FFOutputFormat ff_anne_muxer;\n"
         "extern const FFInputFormat  ff_vmf1_demuxer;\nextern const FFOutputFormat ff_vmf1_muxer;\n")
    edit(root / "libavformat" / "Makefile", "OBJS-$(CONFIG_FLAC_DEMUXER)",
         "OBJS-$(CONFIG_ANCL_DEMUXER)              += ancldec.o\n"
         "OBJS-$(CONFIG_ANCL_MUXER)                += anclenc.o\n"
         "OBJS-$(CONFIG_ANNE_DEMUXER)              += annedec.o\n"
         "OBJS-$(CONFIG_ANNE_MUXER)                += anneenc.o\n"
         "OBJS-$(CONFIG_VMF1_DEMUXER)              += vmf1dec.o\n"
         "OBJS-$(CONFIG_VMF1_MUXER)                += vmf1enc.o\n", after=False)

    # ---- configure
    conf = root / "configure"
    edit(conf, "  --enable-libopus         enable Opus de/encoding via libopus [no]\n",
         "  --enable-libancle        enable ANCLE de/encoding via libancle (vmf1 repository) [no]\n"
         "  --enable-libanle         enable ANLE de/encoding via libanle (vmf1 repository) [no]\n")
    edit(conf, "    libopus\n", "    libancle\n    libanle\n", after=False, once_key="    libancle\n    libanle\n")
    edit(conf, 'libopus_decoder_deps="libopus"\n',
         'libancle_decoder_deps="libancle"\nlibancle_encoder_deps="libancle"\n'
         'libanle_decoder_deps="libanle"\nlibanle_encoder_deps="libanle"\n', after=False)
    edit(conf, 'matroska_muxer_select=', 'vmf1_muxer_select="iso_writer"\n', after=False)
    edit(conf, "enabled libopus           && {",
         "enabled libancle          && { check_pkg_config libancle ancle ancle/ancle.h ancle_decoder_decode_at ||\n"
         "                               require libancle ancle/ancle.h ancle_decoder_decode_at -lancle; }\n"
         "enabled libanle           && { check_pkg_config libanle anle anle/anle.h anle_decode_block ||\n"
         "                               require libanle anle/anle.h anle_decode_block -lanle; }\n", after=False)
    print("FFmpeg tree patched for", MARK)


if __name__ == "__main__":
    main()
