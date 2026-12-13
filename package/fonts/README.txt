WenQuanYi Micro Hei / 文泉驿微米黑
==================================

wqy-microhei.ttc ships with lightreader so that Chinese text always has a face
on a stock Kindle: its own CJK face is not reliably found by a third-party app,
and the first device build fell back to a Latin font and drew every character as
a box. stb_truetype does handle CFF/OTF outlines, it just never saw the file.

License: Apache License 2.0 (the upstream project offers a choice of
Apache-2.0 or GPL-3+ with font exception; lightreader uses Apache-2.0).

Copyright: 2008-2009, The WenQuanYi Project Board of Trustees
           2008-2009, Qianqian Fang [FangQ]
           2008-2009, mozbug
           Based on the Google Droid font family (2006-2008, Google
           Corporation / Steve Matteson, Ascender Corp.)
           Some CJK punctuation imported from Ume-Font (Electronic Font Open
           Laboratory, Wada Laboratory, the University of Tokyo)

Upstream: https://sourceforge.net/projects/wqy/files/wqy-microhei/
Package source used here:
  https://github.com/anthonyfok/fonts-wqy-microhei
  wqy-microhei.ttc, sha256
  e4bca8df123ce01b104780f576ea1a58b9a5ff1662a91124b6d3180cb6c88212

NOTICE.txt next to this file is the Debian copyright file for that package and
contains the full license metadata.

The Apache-2.0 text is at https://www.apache.org/licenses/LICENSE-2.0

Usage in lightreader: the reader scans, in order,

  /mnt/us/lightreader/fonts          (drop your own .ttf/.ttc/.otf here)
  /mnt/us/fonts
  /mnt/us/extensions/lightreader/assets/fonts   (this font)
  /usr/java/lib/fonts               (firmware)
  /usr/share/fonts

and picks the first face that can actually rasterise both 中 and 文. Setting
`font = /mnt/us/lightreader/fonts/whatever.ttf` in config.ini overrides it.
