// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
struct Certificate { const char *path, *pem; };
extern const Certificate kCertificates[];   // the last one has no path
