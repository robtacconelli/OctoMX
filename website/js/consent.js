// SPDX-License-Identifier: GPL-3.0-or-later
// website/js/consent.js: the Google tag of octomx.com, and the question before it in Europe. Only in a
// build with a tag id (website/site.json or tools/site/build.sh --gtm): the build puts the id into the
// address below and loads this file on both pages as a plain script in <head> (no async, no defer), so
// it runs before the rest of the page. It is the only place where the address of gtm.js appears: no
// page has a script element for a Google host, this file adds it when the tag may load.
//
// Who is asked: a visitor whose browser time zone is in Europe (the EU and EEA, the United Kingdom and
// Switzerland, see the table) or that gives no time zone or one that cannot be placed. Before a choice
// nothing is requested from Google and nothing is stored. Elsewhere the tag loads at once, without a
// question. Global Privacy Control and Do Not Track count as "No thanks" everywhere, without asking.
// The choice is the one value this site stores: the entry KEY in the browser's local storage, "granted"
// or "denied" with the time, for 6 months; then the panel asks again (in Europe and elsewhere). "Cookie settings" in the footer (any
// element with data-consent="open") opens the panel again. "No thanks" after the tag has loaded tells
// it that consent is withdrawn (consent mode), switches Google Analytics off for the rest of the visit
// (ga-disable-<measurement id>) and removes the Google Analytics cookies (_ga, _ga_*).
// The panel is the <template id="consent-tpl"> of the page (made by the build), so its markup, icon and
// texts are in the HTML and the Content-Security-Policy needs nothing inline.
(function () {
  "use strict";
  var TAG = "https://www.googletagmanager.com/gtm.js?id={{GTM}}";
  var KEY = "octomx-consent";
  var MONTHS = 6;

  // Time zones in which the visitor is asked, besides every "Europe/..." zone (the EU, the EEA, the
  // United Kingdom and its Crown Dependencies, Switzerland, and a few more countries of Europe, which is
  // harmless). A zone of the form <continent or ocean>/<place> that is not here is placed outside
  // Europe; anything else (no time zone, UTC, Etc/..., an old name such as "CET" or "GB") counts as
  // Europe. Old spellings that browsers still report are listed next to the current ones.
  var EUROPE = [
    // Portugal: the Azores and Madeira. Spain: the Canary Islands, Ceuta and Melilla
    "Atlantic/Azores", "Atlantic/Madeira", "Atlantic/Canary", "Africa/Ceuta",
    // Iceland (EEA), the Faroe Islands (Denmark), Svalbard and Jan Mayen (Norway, EEA)
    "Atlantic/Reykjavik", "Atlantic/Faroe", "Atlantic/Faeroe", "Arctic/Longyearbyen", "Atlantic/Jan_Mayen",
    // Cyprus
    "Asia/Nicosia", "Asia/Famagusta",
    // the outermost regions of France that belong to the EU: Guadeloupe, Martinique, French Guiana,
    // Reunion, Mayotte, Saint-Martin
    "America/Guadeloupe", "America/Martinique", "America/Cayenne", "Indian/Reunion", "Indian/Mayotte",
    "America/Marigot",
    // overseas countries and territories of France, the Netherlands and Denmark: not EU territory, asked
    // as well (Saint-Barthelemy, Saint-Pierre and Miquelon, French Polynesia, New Caledonia, Wallis and
    // Futuna, the French Southern Lands; Aruba, Curacao, Sint Maarten, Bonaire, Sint Eustatius and Saba;
    // Greenland)
    "America/St_Barthelemy", "America/Miquelon", "Pacific/Tahiti", "Pacific/Marquesas", "Pacific/Gambier",
    "Pacific/Noumea", "Pacific/Wallis", "Indian/Kerguelen",
    "America/Aruba", "America/Curacao", "America/Lower_Princes", "America/Kralendijk",
    "America/Nuuk", "America/Godthab", "America/Danmarkshavn", "America/Scoresbysund", "America/Thule"
  ];
  var PLACED = /^(Africa|America|Antarctica|Asia|Atlantic|Australia|Indian|Pacific)\/[A-Za-z]/;

  function inEurope(tz) {
    if (!tz || typeof tz !== "string") return true;
    if (tz.indexOf("Europe/") === 0 || EUROPE.indexOf(tz) >= 0) return true;
    return !PLACED.test(tz);
  }

  var w = window, doc = document, nav = navigator;
  w.dataLayer = w.dataLayer || [];
  function gtag() { w.dataLayer.push(arguments); }
  w.gtag = gtag;

  var tz = "";
  try { tz = Intl.DateTimeFormat().resolvedOptions().timeZone || ""; } catch (e) { tz = ""; }
  var europe = inEurope(tz);
  function yes(v) { return v === "1" || v === "yes"; }
  var signal = nav.globalPrivacyControl === true || yes(nav.doNotTrack) || yes(w.doNotTrack) || yes(nav.msDoNotTrack);

  // the stored choice: "granted" or "denied"; "expired" when it is older than MONTHS (it stays until
  // the visitor answers again, so that a "No thanks" is asked again and not silently undone); "" when
  // there is none or it cannot be read (a value of another form is removed)
  function readChoice() {
    var v = null;
    try { v = w.localStorage.getItem(KEY); } catch (e) { return ""; }
    if (v === null) return "";
    var m = /^(granted|denied):(\d{10,16})$/.exec(v);
    if (!m) {
      try { w.localStorage.removeItem(KEY); } catch (e) { /* nothing to do */ }
      return "";
    }
    var until = new Date(+m[2]);
    until.setMonth(until.getMonth() + MONTHS);
    return until > new Date() ? m[1] : "expired";
  }
  function storeChoice(c) {
    try { w.localStorage.setItem(KEY, c + ":" + Date.now()); } catch (e) { /* this visit only */ }
  }

  // "granted": the tag loads; "denied": nothing of Google; "": not chosen yet, the panel asks (in
  // Europe, or anywhere once a choice is older than MONTHS)
  var stored = readChoice();
  var state = signal ? "denied"
    : (stored === "granted" || stored === "denied") ? stored
    : (europe || stored === "expired") ? "" : "granted";
  var loaded = false;

  // consent mode first; the site has no advertising, so the ad signals stay denied whatever the choice
  gtag("consent", "default", {
    ad_storage: "denied", ad_user_data: "denied", ad_personalization: "denied",
    analytics_storage: state === "granted" ? "granted" : "denied"
  });

  // the 'js' command right before gtm.js is added: after the consent default and, in Europe, after the
  // update of "Accept", so that the first page view already has the consent it was given
  function loadTag() {
    if (loaded) return;
    loaded = true;
    gtag("js", new Date());
    var s = doc.createElement("script");
    s.async = true;
    s.src = TAG;
    (doc.head || doc.documentElement).appendChild(s);
  }
  // Google Analytics on or off for this visit (ga-disable-<measurement id>), for every measurement id
  // the container started: the ids the tag lists, and the id in the name of its cookie _ga_<id>
  var gaIds = [];
  function analyticsOff(off) {
    var g = w.google_tag_manager;
    function add(id) { if (gaIds.indexOf(id) < 0) gaIds.push(id); }
    if (g) {
      for (var id in g) {
        if (Object.prototype.hasOwnProperty.call(g, id) && /^G-[A-Z0-9]+$/.test(id)) add(id);
      }
    }
    document.cookie.split(";").forEach(function (c) {
      var m = /^\s*_ga_([A-Z0-9]+)=/.exec(c);
      if (m) add("G-" + m[1]);
    });
    gaIds.forEach(function (i) { w["ga-disable-" + i] = off; });
  }
  // the Google Analytics cookies of this site, for the host and every parent domain they may be set on
  function removeCookies() {
    var names = [], host = location.hostname, domains = [""];
    document.cookie.split(";").forEach(function (c) {
      var n = c.split("=")[0].trim();
      if (/^(_ga|_ga_[A-Za-z0-9]+|_gid|_gat[A-Za-z0-9_]*)$/.test(n)) names.push(n);
    });
    if (!names.length) return;
    if (!/^[0-9.]+$/.test(host)) {
      var parts = host.split(".");
      for (var i = 0; i < parts.length - 1; i++) domains.push("; domain=" + parts.slice(i).join("."));
    }
    names.forEach(function (n) {
      domains.forEach(function (d) { document.cookie = n + "=; max-age=0; path=/" + d; });
    });
  }

  function choose(c) {
    storeChoice(c);
    state = c;
    if (c === "granted") {
      analyticsOff(false);
      gtag("consent", "update", { analytics_storage: "granted" });
      loadTag();
    } else {
      gtag("consent", "update", { analytics_storage: "denied" });
      analyticsOff(true);
      removeCookies();
    }
  }

  if (state === "granted") loadTag();
  else removeCookies();

  // ------------------------------------------------------------------ the panel
  var panel = null, opener = null;

  function $(sel, el) { return (el || doc).querySelector(sel); }

  function closePanel() {
    if (!panel) return;
    var hadFocus = panel.contains(doc.activeElement);
    panel.parentNode.removeChild(panel);
    panel = null;
    doc.documentElement.classList.remove("consent-open");
    w.removeEventListener("resize", fit);
    if (opener && hadFocus) opener.focus();
    opener = null;
  }
  // room under the page for the panel, so that nothing has to stay behind it (the page does not move)
  function fit() {
    if (panel) doc.documentElement.style.setProperty("--consent-h", Math.ceil(panel.getBoundingClientRect().height) + "px");
  }

  function openPanel(from) {
    var tpl = doc.getElementById("consent-tpl");
    if (!tpl || !tpl.content) return;
    if (panel) closePanel();
    panel = tpl.content.firstElementChild.cloneNode(true);
    opener = from || null;
    var chosen = state !== "" || signal;
    var now = $(".consent-now", panel), x = $(".consent-x", panel);
    if (signal) {
      now.textContent = "Your browser sends Global Privacy Control or Do Not Track, so nothing is counted on this site and nothing is asked.";
      now.hidden = false;
      $("[data-consent=accept]", panel).hidden = true;
      $("[data-consent=decline]", panel).hidden = true;
      $(".consent-ok", panel).hidden = false;
    } else if (chosen) {
      now.textContent = state === "granted" ? "Now: visits are counted." : "Now: nothing is counted.";
      now.hidden = false;
    }
    x.hidden = !chosen;
    panel.addEventListener("click", function (e) {
      var b = e.target.closest ? e.target.closest("[data-consent]") : null;
      if (!b || !panel || !panel.contains(b)) return;
      var what = b.getAttribute("data-consent");
      if (what === "accept") choose("granted");
      else if (what === "decline") choose("denied");
      else if (what !== "close") return;
      closePanel();
    });
    panel.addEventListener("keydown", function (e) {
      if (e.key === "Escape" && chosen) { e.preventDefault(); closePanel(); }
    });
    var skip = $(".skip");
    if (skip && skip.parentNode === doc.body) doc.body.insertBefore(panel, skip.nextSibling);
    else doc.body.insertBefore(panel, doc.body.firstChild);
    doc.documentElement.classList.add("consent-open");
    fit();
    w.addEventListener("resize", fit);
    if (from) panel.focus();
  }

  function ready() {
    Array.prototype.forEach.call(doc.querySelectorAll("[data-consent=open]"), function (a) {
      a.setAttribute("aria-haspopup", "dialog");
      a.addEventListener("click", function (e) { e.preventDefault(); openPanel(a); });
    });
    if (state === "") openPanel(null);
  }
  if (doc.readyState === "loading") doc.addEventListener("DOMContentLoaded", ready);
  else ready();
})();
