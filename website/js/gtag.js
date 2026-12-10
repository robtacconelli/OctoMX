// SPDX-License-Identifier: GPL-3.0-or-later
// website/js/gtag.js: the first half of the Google tag, in a file of the site so that the
// Content-Security-Policy needs no 'unsafe-inline'. The pages load it without async or defer,
// right before the async gtm.js: a plain script runs before the parser reaches the next element,
// so dataLayer and the 'js' command are there before gtm.js can run. Only in a build with a tag
// id (website/site.json or tools/site/build.sh --gtm); a build without one leaves it out.
window.dataLayer = window.dataLayer || [];
function gtag() { dataLayer.push(arguments); }
gtag("js", new Date());
