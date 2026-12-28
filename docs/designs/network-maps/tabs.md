# The Networks page: one tab per network

Status: built, with the maps. Overview: [README.md](README.md). What the pictures share:
[shared-design.md](shared-design.md).

**Decided on 24 December 2026:** the tabs `OctoMX Peer Network` and `Other Protocol Networks` go. In their place comes
`Overview` and then one tab for each network. A network's tab has everything about it: its state, its controls, its servers
or peers, and its map. The first design had the maps in a third tab beside the two old ones.

**Decided by the owner on 27 December 2026:** "maps are good, but I want to keep the "Other Protocol Networks" tab as it
is. It's good and allows to have a global snapshot." and "I would call it simply "Protocol Networks" and the next tab should
be like "Networks maps" and inside the possibility to select each network. Just to not have too many tabs under networks."
The page has three tabs since 6.17:

```
[Overview][Protocol Networks][Network Maps]
                              [OctoMX][BitTorrent][eD2k][Kad][Gnutella][Soulseek]
                              [ed3k (preview)][Rats][Web][HTTP][I2P]
```

- `Protocol Networks` is the tab `Other Protocol Networks` of 6.16 under its new name: the same tree, rows, nine buttons in
  the same order, menu, keys, double click, `Delete`, folded rows and `Connection Test...`. No map is in it. Its rows come
  from the one reader of the servers that the network views use (`ServerSource`), and its buttons call the actions of the
  network views (`ServerActions`): what a network cannot do (the table below) is greyed there, as the nine buttons stand
  over all networks. The table "From `Other Protocol Networks`" below is where each of its rows went on `Network Maps`; on
  `Protocol Networks` every row of it works as in 6.16.
- `Network Maps` holds the eleven network views of the table below, unchanged, and a chooser above them: the row of the
  networks with the squares of their states (`NetworkChooser`, one piece that another form, a drop-down or a list at the
  left, can replace). The owner chose the row of buttons.
- One function opens a network's view from anywhere (`NetworksPage::openNetwork`): `Network Maps`, that network chosen.
- `Hide Addresses` hides every address, host, port and ID in both tabs: the tree, the lists of the views, their labels and
  tool tips, `Server Messages`, the questions, the clipboard. How a row's name reads is decided by ONE function per network
  (`src/ui/models/row_names.cpp`, through `ServerModel::rowName` and `nodeName`); the tree, the network's view and
  `Server Messages` call it and have no rule of their own. The kinds of text are in `src/ui/kit/address_privacy.h`: a
  name, a program (a version of four numbers stays), a free text.
- `Remove` of a selection across networks asks network by network, in the tree's order, each with its network's own
  question; nothing of a network goes before its question was answered, and `Cancel` stops the rest. `Add` of the tree is
  always enabled, as in 6.16 (the window opens on eD2k when the selected network cannot add). `Export .MET` writes the
  core's names as they are, as in 6.16.
- Tests: `tests/ui/tst_protocol_tab.cpp` (the three tabs, every network on the chooser at every width, the tree of 6.16 and
  every row of the table below on it, the same action from the tree and from a view, `Hide Addresses` with hostile names,
  the migration, 7,000 rows), `tests/ui/tst_network_tabs.cpp` (the network views).

The rest of this file is the design of the network views of 24 December, now inside `Network Maps`.

**The rule for this change:** whatever the two old tabs show or do has a place in the new ones. The tables below are the
check list, and the old tabs are removed only when every row of them is done.

## The tabs

```
[Overview][OctoMX][BitTorrent][eD2k][Kad][Gnutella][Soulseek][ed3k][Rats][Web][HTTP][I2P]
```

- The order is fixed. A network that is switched off keeps its tab, because the tab is where it is switched on.
- A small square on each tab has the colour of the network's state, with the colours of today's list (`serverConnected`,
  `serverConnecting`, `serverDisconnected`, `inactiveText`). The tool tip says the state in words. `Overview` has none.
- **HTTP and I2P** had no row of servers in the old tabs. HTTP's tab lists the servers of the running downloads and has no picture;
  I2P's has the charts of the router and the contacts.
- **Width:** twelve tabs have 92 pixels each at 1104, and 66 at 800. The strip goes to two rows of six when the widest name
  does not fit. Names of networks are not translated, so only `Overview` differs between languages. `TabStrip` needs both the
  second row and the square.
- [27 December] The tab shown last is kept by name in `ui/networksTab` (`overview`, `protocol`, `maps`) and the network chosen
  on `Network Maps` in `ui/networksMap`. The old `ui/networksSubTab` becomes the name at the start (0: `overview`, 1:
  `protocol`, `migrateLegacySettings`); the columns of the tree (`ui/columns/servers`) are the tree's again. A profile without
  the setting starts on `Overview`.
- A network's view is built when it is first chosen and reads its network's map only while `Network Maps` is on the screen with
  that network chosen. The tree of `Protocol Networks` reads its rows only while it is on the screen.

## Overview

```
+---------------------------------------------------+----------------------------------+
| [      Connect      ]   [     Disconnect      ]   | Network      State      Closed.. |
| +- Connection Status ---------------------------+ | [x] OctoMX   Connected: 6 peers  |
| | (lamp) Ready                                  | | [x] BitTor.. DHT: 300 nodes, ..  |
| |        You can search and download now.       | | [x] eD2k     Connected to ...    |
| |        I2P: Off          [Connection Test...] | | [ ] Soulseek Needs an account    |
| +-----------------------------------------------+ |                                  |
| +- Network Identity ----------------------------+ |                                  |
| |   Screen Name: moonwalk_40162      [ Change ] | |                                  |
| +- Connection Type -----------------------------+ |                                  |
| | ( ) Make a secondary connection ...           | |                                  |
| |     (its explanation)                         | |                                  |
| | (o) Make a primary connection ...             | |                                  |
| |     (its explanation)                         | |                                  |
| +-----------------------------------------------+ |                                  |
+---------------------------------------------------+----------------------------------+
```

- [6.18] The left part is the classic column of the `OctoMX Peer Network` tab of 6.13 (UI_SPEC 3.1.1), its group boxes, its order
  (secondary first) and its explanation texts; the list of networks takes the room beside it. The column fits the smallest
  window (647 x 542) because the explanations take only the lines they need.
- The list has one row per network, HTTP included. A double click or Enter connects the network, as in 6.13; `Open Tab` of
  its menu (or the strip) shows its tab. The box in front of the name is the row's check state and switches the network on or
  off as the check box in Settings does: a click on the box (not beside it) or Space, no question.
- `Closed to others` has the words of `ReachNote::rowWords`, and the row has its tool tip. `reachNotes()` names only networks
  that are closed, so an empty field does not mean open, and the column never says so. It is empty for eD2k with a LowID and for
  Kad as well, because their state says it already.
- There is no column for the speed. Only eD2k and BitTorrent report one of their own (`NetworkStatus::rateDownBps`), and Kad
  reports that of eD2k. The Bandwidth page has the speeds.
- The menu of a row: `Open Tab`, `Connect`, `Disconnect`, `Enabled`, `View Server Messages` (the whole network, as in 6.13),
  `Settings...`, `Select All`. With several rows selected it acts on all of them, as today.

## A network's tab

```
+--------------------------------------------------------------------------------------+
| (sq) Connected: 631 contacts, firewalled       [x] Enabled [Connect][Disconnect]     |
|                                                [Settings...][Pause]                  |
| [Add...][Remove]                     <- only the buttons this network can use        |
+--------------------------------------------------------------------------------------+
|  the panes of its map                (the file of the network)                       |
+--------------------------------------------------------------------------------------+
|  the list of its servers, peers or indexes                                           |
+--------------------------------------------------------------------------------------+
```

- **The controls never depend on the map.** A tab without a map yet is the header, the buttons and the list, over the full
  height. That is step 1.
- When the window is small, the panes give way first and the list keeps at least five rows. Between them is a splitter
  (`ProportionalSplitter`), so somebody who only wants the list can close the panes.
- The status line has the text of today's network row (`ServerModel::networkStateText()`), with the words about
  reachability and the same tool tip; while the tab is on the screen, the words of its map follow (`NetworkView::headerWords`).
- `Settings...` opens the page of that network: `wpn`, `bt`, `ed2k`, `kad`, `gnutella`, `soulseek`, `ed3k`, `rats`, `web`,
  `http`, `i2p`. This is new, the old tabs had no way there.
- `Pause` is there only when the tab has a map. It keeps the picture and the list as they are (the header goes on); `Go On`
  shows what came meanwhile.

### One list, not two

The list of a tab has **all rows `servers(net)` gives today**, and later the nodes of the map as well. A server and a dot that
mean the same thing are one row. For this, `MapNode::id` is the `ServerEntry::id` wherever there is one, so `Connect` and
`Remove` work on a dot without another table. Where this matters:

| Network | Rows that are in `servers()` and not among the map's nodes |
|---|---|
| BitTorrent | Bootstrap routers, nodes the user added, and **trackers the user added for all public torrents** |
| Kad | Bootstrap nodes. The other way round, `servers()` has only the 40 closest contacts and the map up to 2,000 |
| OctoMX | Bootstrap peers that are not linked |
| Gnutella | Remembered ultrapeers without a link |
| ed3k | Nodes the user added that have no connection. Their `id` is the node's ID in hex |

They come first or last in the list with their own word in the column `Kind`, and the map does not draw them.

## Where everything goes

### From `OctoMX Peer Network`

| Today | New place |
|---|---|
| Lamp, headline, detail, with the note that others can hardly reach you | `Overview` |
| `Connect`, `Disconnect` (all networks) | `Overview` |
| `Connection Test...` | `Overview` |
| The I2P line | `Overview` and the I2P tab |
| Screen name and `Change` | `Overview` |
| Connection type | `Overview` |
| The fields of the status bar and their tool tips | Unchanged on every tab: they are about the whole program |

### From `Other Protocol Networks`

| Today | New place |
|---|---|
| The row of a network with state and reachability | `Overview`, and the header of its tab |
| The rows below it | The list of its tab |
| `Connect`, `Disconnect` with nothing selected | `Overview` |
| `Connect`, `Disconnect` on a network row | The header of its tab, and the menu on `Overview` |
| `Connect`, `Disconnect` on a server, double click on a server | The list of its tab: button, menu, double click |
| `Stop Attempts` | `Disconnect` in the header. Both call `disconnectNetwork()` today, so `Disconnect` stays enabled while the network is connecting, and its tool tip says that it also stops the attempts |
| `Add`, `Edit`, `Remove`, the Delete key | The tabs of the networks that can do it, see below |
| `Find .MET`, `Import .MET`, `Export .MET` | eD2k. The import of an `.ed3knod` file goes to ed3k |
| `Enabled` in the menu | The header, and the box on `Overview` |
| `View Server Messages` for a network or a server | Every network's tab but I2P, and the menu on `Overview` (the whole network) |
| `Connection Test...` | The right end of the button row of every network's tab |
| `Select All`, and menus that act on all selected rows | Every list |
| Rows folded away until they are opened | Not needed: each list has one network |

### What each network can do

Today the same nine buttons stand over all networks, also where nothing happens. The core decides what works
(`addServer()`, `removeServer()`, `connectServer()`, `disconnectServer()` of each plugin):

| Network | Add | Remove | Edit | Connect a row | Disconnect a row | Other |
|---|---|---|---|---|---|---|
| OctoMX | A bootstrap peer | A bootstrap peer | Yes | Bootstrap peer | A linked user | |
| BitTorrent | A DHT node, or a tracker for all public torrents | Both | Yes | Asks the node | No | |
| eD2k | A server | Yes | Yes | Leaves the current server and tries this one | Yes | Find, Import, Export, messages |
| Kad | A bootstrap node | Bootstrap nodes only | Yes | Asks the node | No | |
| Gnutella | An ultrapeer | Yes | Yes | Yes | Yes | |
| Soulseek | No | No | No: the server is in Settings | Logs in | Logs out | Messages |
| ed3k | **New:** a node by its `ed3k:node` link | Nodes that were added | No | No | No | Import of `.ed3knod` |
| Rats | No | No | No | No: a linked peer is linked already | Yes | |
| Web | No, see below | A definition the user installed | No | `Switch On` | `Switch Off` | |
| HTTP | No | No | No | No | No | |

- [6.18] **The window for `Add` and `Edit` keeps the `Network:` choice of 6.13,** set to the tab's network: `Edit` to another
  network moves the server there (removed here, added there), as before.
- The window gets the right port for each network, and a port nobody typed follows the network chosen. Before, it always
  started with 4661, the one of eD2k.
- **`Add` for ed3k** is new for the user. The plugin can do it, and today's window does not offer ed3k. It takes one link, not
  host and port. A link that names a node *list* (`ed3k:nodes`) still goes through Add Link... with its question.
- **`Add` for Web stays out.** The plugin would install a definition from a file or an address, but the window has never
  offered it, and fetching one from an address deserves a question of its own.
- `Remove` on a built-in index would only switch it off, so it is offered for installed definitions only.
- What a network cannot do is not there, instead of being gray. What cannot be done right now is gray.

The table is one small struct per network in the window (`NetworkActions`), not a new call to the plugins: it changes only
when a plugin is changed. A test compares it with this table.

## Scripts, names and other callers

- [27 December] `selectSubTab()` takes the name of a tab (`overview`, `protocol`, `maps`), its place on the strip (`0`, `1`,
  `2`) or a network's key (`octomx`, `bittorrent`, `ed2k`, ...: `Network Maps` with that network). `wpn` (and its legacy name)
  opens `Overview`; `other` and `opennap`, the names of 6.16, open `Protocol Networks` again. **`octomx` keeps the meaning of
  6.17:** the network's own view.
- `expect-subtab networks <name or number>` reads its argument as `subtab` does (`NetworksPage::tabName`); `maps` passes with
  any network chosen.
- The tabs themselves are `subtab_overview`, `subtab_protocol`, `subtab_maps` (strip `networksTabs`); the networks on the
  chooser are `subtab_octomx`, `subtab_kad`, ... (strip `networkMapsTabs`). The list of `Overview` is `networkList`, the tree
  of `Protocol Networks` is `serverList` with the buttons of 6.16 (`btnSrvConnect`, `btnSrvStop`, ..., `btnConnectionTest2`). The buttons of the header are
  `btnNetConnect_<network>`, `btnNetDisconnect_<network>`, `btnNetSettings_<network>`, `btnMapPause_<network>`.
- The buttons of Overview keep their object names (`btnConnect`, `btnConnectionTest`, ...). Those of a network's tab get the
  network at the end (`btnSrvAdd_kad`, `btnImportMet_ed2k`, `btnConnectionTest_ed2k`), and the lists are
  `serverList_<network>`.
- Changed with it: `tools/shots*.sh`, `tools/mac/shots.sh`, `tests/ui/qa1/shots.sh`, `tests/ui/qa1/soak.sh` and
  [UI_SPEC.md](../../UI_SPEC.md) 8.2. Still to change: the picture of the page on the website.
- The notes for translators in `src/core/diag/diag_rules.cpp` name the old tab. They are corrected when upstream takes the
  change. Until then they would only cause conflicts.

## Code

```
src/ui/pages/networks_page.{h,cpp}            the strip, which tab is shown, the calls other files use, openNetwork()
src/ui/pages/networks/overview_tab.{h,cpp}    Overview
src/ui/pages/networks/protocol_tab.{h,cpp}    Protocol Networks: the tree, its buttons and menu
src/ui/models/network_tree_model.{h,cpp}      the rows of Protocol Networks
src/ui/pages/networks/network_maps_tab.{h,cpp} Network Maps: the chooser (NetworkChooser) and the view chosen
src/ui/pages/networks/server_source.{h,cpp}   the one reader of NetworkService::servers() (one per core; news once per turn)
src/ui/models/row_names.{h,cpp}               how a row of each network is named, under Hide Addresses too
src/ui/pages/networks/server_actions.{h,cpp}  Connect, Disconnect, Add, Edit, Remove of rows: their windows and questions
src/ui/pages/networks/network_tab.{h,cpp}     header, buttons, splitter and list of one network
src/ui/pages/networks/network_actions.{h,cpp} what each network can do
src/ui/pages/maps/network_view.h              what a network adds: columns, panes (building-a-tab.md)
src/ui/models/network_list_model.{h,cpp}      the rows of Overview
src/ui/models/server_model.{h,cpp}            the rows of one network, no longer a tree
```

`NetworksPage` keeps the functions others call: `importList()`, `viewServerMessages()`, `reachNotes()`, `statusFields()`.
Nothing changes in the core, the plugins or the API for step 1.

What must stay as it is: nothing is refreshed while the page is hidden (`[iss-7]`), reachability is asked at most once a second
(`[fw-ui]`), and only the tab that is shown fills its list.

**Conflicts with upstream.** This replaces most of `networks_page.cpp`, so each upstream change to that file has to be moved
by hand to the new files. Upstream touches it when a network is added or a button changes. The new files keep the names of the
old functions to make this easier.

## Tests

- `tests/ui/tst_network_tabs.cpp`: every row of the tables above. For each network: the buttons that are there, and what each
  one calls, with a core that writes the calls down.
- No row is lost: for every network, the list has each `id` of `servers(net)`.
- `ui/networksTab`: kept, unknown name, a profile with only the old setting, the old setting is not written.
- The strip at 800 and 1104 pixels, at 100 to 200 %, in all languages, with the fit detector.
- To change because they open the old tabs: `tst_uid_wiring`, `tst_fwui`, `tst_uig`, `tst_uih`, `tst_iss3`, `tst_conntest`,
  `tst_set1_colors`, `tst_smoke`, `lang_fit`. What they check stays, only the place differs.

## Steps

All three are done.

1. **The tabs with what is there today,** without a map: `Overview`, OctoMX, BitTorrent, eD2k, Kad, Gnutella, Soulseek, ed3k,
   Rats, Web. The old tabs go in the same step. It can be released alone.
2. The shared part of the maps with Kad and eD2k, and from there the order of the [overview](README.md#order). A map moves
   into a tab that is already there.
3. The I2P tab comes with its charts ([i2p.md](i2p.md)). The HTTP tab comes with its list of servers and the connections used
   to each ([http.md](http.md)). It has no map.
