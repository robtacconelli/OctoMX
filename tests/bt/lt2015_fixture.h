// SPDX-License-Identifier: GPL-3.0-or-later
// [lt-1] A download as an updating user has it: written by libtorrent 2.0.15 (OctoMX up to 5.10), read by the
// current version in tst_bt_restart. Two files of 100000 bytes (byte i of the torrent is
// char(i * 31 + (i >> 8))), pieces of 32 KiB, only the first file wanted and complete, paused; the part file
// holds the rest of the piece both files share. qCompress + base64.
#pragma once

namespace lt2015 {
inline constexpr char kTorrent[] =
    "AAABcXjaS7GwSszLyy/NS041MrXKKCkpsNLXN7Q00jPQM9Iz1IfJGRpbJRelJpZk5ucppCSWpGYamluaGVsaGFhapJpYZeal5aeY"
    "WqVl5qQW56SYWeWk5qWXZGQaGoAAUL4gsSQjx9QqUS8pMy81FbeCJIgCoEBeYm6qsVV+ToqhkVVBZmpyqgJUi7GRuZlFqhlEsNjQ"
    "xMAqSCv0DbPcxkK1go8sYS/3LdvV558UcnV5ocuzNXMZl6/nS9N9/qT61Acxaqv7e7Wnyv4jm9Rird/uQbfPTRLg4bRJtbAqLcrR"
    "zcksLjEyQA9NI32gf1IBDemOaQ==";
inline constexpr char kResume[] =
    "AAAFLnjarVS/axRBFE4wCIKIhVpYyGFhEbi7nb273dtBsBEshajBbpnbeZcdnJ2d7Mzml4X/gFjYW0jANOKP1iKdjYVdQLCVSEDB"
    "1CL4Zvf2kouIjdPN9773zZv3vhlOCGWJFWsQW5GBIEA8yjgHPtmHUdCLPC8aVgEp84RZkauAGs0KA2RAmdZyMxY6HgtpoXASPmWl"
    "zeOMKbYCXHhA+jTJMy3B/iEcAenRpIBKtsWZnT2UUC4MG0mIeWqd0hEgDZ8FNGw4IKI8X1cyZzwuUC6WIhNWtImjYo3QHudFxqzv"
    "UylGNi8KULZVgCkzaLk4ll/R1qAwWJO7UK9CYl2IvBB2U4o+4Ek1roRJm1t5ENHUWm0AuJHQo8LXCPapUOOcDyoVI3lAJagVmwri"
    "uYVxzWwqsZedkVCY+1fCqCYgoFiG+rnkWK4WkEBrktLzw2AIQQ0a0vfo0uK9b6euvF29pg8Xlg92X7x7cnt0d29n9eb+y2fzO6/P"
    "jdtfvzz88OPS/+b92nu8dePw9OXtxZ+3lj5/fHr+7Jnr2CDXi3bKTOp71N75dH/51RZ7v331Qhge7C99332DRjui9Hw694+FU5DM"
    "2LiZ+oy3hnUMB6LixoIzBFITSl2lelXG1BaNB4bU73gdMuh4aPiMbaCUUpA4yxpBgjAMfTJwWi5WSx3DZ4elyuxYJdPcfhVo7oCv"
    "5mRIqD+zcMqsNI4MA6oBiw3oo7m5+ecXg8nWo5heWWHq3pAu4MLGNR4J6TwuBCJqGP4EzmsexQ06Mc5y7nyNhbutUCuN04kjrJbY"
    "JcHkUfM991GYlBUwTR1QY3Mdr6c4A3zofNOBPWpKDUU8UXVQQG1uj2k1X0eN1m2tsCG1BUse4P2k9AfVi6PdLonckPwO6TKl8lIl"
    "+E5wJHXetJiwAWb/hiEtC9mWwljpk5OKfhdH1wX4DYPDz7s=";
inline constexpr char kParts[] =
    "AACEAHja7dlTcJxhFIDhLVPbtm3btm3bTJnGSRuzadTGttXYdm3b7dVOp//sdKaZpknf/9xlZq/eye435zwSiUROIpGXfPtpJD/m"
    "17/FEUcccc" "QRRxxxxBGnOOZuhXZj15y6HJj/pdnQJYf1PNPf1Os7Z7eGY/yTal2nbL5gHXGnfNsxq+VNA/I+Nx2y+JCuR9rrun1m"
    "71J3iHtctcvkTQpW4bfLtRm96qSJf+6nJoMXHdRxT31Vp/esnWr2sY+qdJ608bcfOG8Zdqts61ErTxj75XxsPGjhAW23lJe1e83c"
    "oWoX87Byp4kbzlmE3izTauSK40a+2R8aDVywX8s1+UWtnjO2q9hGP6jUccL6s+YhNyQtRyw/ZuiT9b7hgPn7LrkkPa/ZY/o2ZZuo"
    "+3Idxq87cyW48FuL4cuOGnhnvmvQf97ei86Jz2p0n7ZV6VrkvYrtx609bRZU8LX5sKVH9L0y3tbvN3ePplPC0+rdpm5RvHq9iIGK"
    "XrB0Byp6wdIdqBj+xUp0oJLwHfyXgUrFj9RfDPR//Ir/eSDIMyczEOSZkxkI8szJDAR55mQGgjxzMgNBnjmZgSDPnMxAkGdOZiDY"
    "uisIBFt3BYFg664gEGzdFQSCrbuCQLB1VxAItu4KAsHWXUEg6NlbGgh69pYGgp69pYGgZ29pIOjZWxoIevaWBoKevaWBoGdvaSA4"
    "fyvA+fsCnL8V4fytBOdvZTh/q8D5WxXO32pw/laH87cGnL814fx9Ec7fl+D8rQXnb204f+vA+VsXzt96cP7Wh/O3AZy/DeH8bQTn"
    "b2M4f5vA+dsUzt+X4fxtBufvK3D+NofztwWcvy3h/G0F529rOH9fhfP3NTh/28D52xbO33Zw/raH87cDnL8d4fztBOdvZzh/u8D5"
    "2xXO325w/naH87cHnL894fztBedvbzh/+8D52xfO335w/vaH83cAnL8D4fwdBOfvYDh/h8D5OxTO32Fw/g6H83cEnL+vw/k7Es7f"
    "UXD+jobzdwycv2Ph/B0H5+94OH8nwPk7Ec7fSXD+Tobzdwqcv1Ph/J0G5+90OH9nwPk7E87fWXD+zobzdw6cv3Ph/J0H5+98OH8X"
    "wPm78Du7PY7k";
inline constexpr char kPartsName[] = ".7453d85856ae7a61c5a322143737e9e652edbeb0.parts";
} // namespace lt2015
