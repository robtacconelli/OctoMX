# Network maps: the shared design

Status: built (types, core, canvas), and used by all maps. Building another one: [building-a-tab.md](building-a-tab.md). Overview: [README.md](README.md). The page and its tabs: [tabs.md](tabs.md).

## What is there already

| Part | Where | Use |
|---|---|---|
| The Networks page | [networks_page.cpp](../../../src/ui/pages/networks_page.cpp) | Gets a tab per network, each with room for a map |
| One plugin per network, called on the main thread | [plugin.h](../../../src/api/mx/plugin.h) | Has the map calls, each with a default ([The plugin](#the-plugin)) |
| `NetworkService`, implemented by `NetworkManager` | [services.h](../../../src/api/mx/services.h), [network_manager.h](../../../src/core/network_manager.h) | Passes the maps on |
| Lists, buttons, colours, scaling | [src/ui/kit](../../../src/ui/kit) | Used as they are |
| A picture from data, with a tool tip and theme colours | [piece_bar.h](../../../src/ui/kit/piece_bar.h), the graphs of the Bandwidth page | The style to follow |

Every plugin except BitTorrent keeps its state on the main thread, so a map can be read there without locks. BitTorrent has a
worker thread and Rats and OctoMX sit on librats, whose peer list can be asked from any thread.

## Two kinds of data

They need different treatment, and mixing them up would be the easiest way to make this slow.

1. **Tables,** what is there now: contacts, servers, users, connections. They can have a thousand rows. Read only while
   somebody looks.
2. **Counters,** how much of something happened: messages by kind, searches of others. A few numbers. They always count, and
   the core notes them every 10 seconds for the last hour. So a chart is full when the view is opened and not an empty box
   that needs an hour.

Beside them there are **runs**: one search or lookup with everybody it asked. The user's own searches are always recorded,
because the map is opened after the search. Lookups the program makes by itself (sources, publishing) are recorded only while
the view is open.

## The model

The types are in [network_map.h](../../../src/api/mx/network_map.h), [map_detail.h](../../../src/api/mx/map_detail.h),
[map_limits.h](../../../src/api/mx/map_limits.h), [map_run_log.h](../../../src/api/mx/map_run_log.h) and one header per
network in [src/api/mx/maps](../../../src/api/mx/maps). Their header comments are the rules; this section says them in short.

### The common part

```cpp
struct MapNode { QString id, name, address; QByteArray place; MapDetail detail; };          // a dot and a row
struct MapStep { QString node, from; qint64 heardOf, asked, answered; int results;
                 QByteArray place; MapDetail detail; };                                       // a node of a run
struct MapRun  { QString id, subject; QByteArray target; qint64 started, ended;
                 int asked, answered, results; QList<MapStep> steps; int stepsLeftOut; MapDetail detail; };
struct NetworkMap { MapId id; qint64 taken; QList<MapNode> nodes; int nodesLeftOut;
                    QList<MapRun> runs; MapDetail detail; };
```

(Shortened: every struct lists its members in `MX_MAP_FIELDS`, and the header has a comment on each.)

- `MapNode::id` is unique in the map while the node is there, and it is `ServerEntry::id` where there is one, so a dot and a
  server are one row. `name` is text from outside, through `mapText()`. `address` is what `Hide Addresses` hides. `place` is
  the first 8 bytes of an ID or a distance, for pictures ordered by ID.
- `MapRun::ended` is 0 while the run goes on. `MapRun::results` is -1 when this kind of run has none or they are not known.
- `NetworkMap::runs` has the newest first. `taken` is when the hub read the map; it is not compared, as a map read again is no
  other map. An empty `NetworkMap::detail` says that the network does not run.

### The parts of a network

What only one network has is a plain struct in `src/api/mx/maps/<network>_map.h`, in the namespace `mx::kadmap`, `btmap`,
`ed2kmap`, `ed3kmap`, `gnutmap`, `httpmap`, `i2pmap`, `octomxmap`, `ratsmap`, `slskmap` or `webmap`: `Node` goes into
`MapNode::detail`, `Step` into `MapStep::detail`, `Run` into `MapRun::detail` and `Figures` into `NetworkMap::detail`. A network
has only those it needs; below, `<ns>` stands for its namespace. A member is named for its meaning and its unit
(`kadmap::Node::lastHello`, `ed2kmap::Node::statusAnswerMs`, `ratsmap::Node::firstResultMs`), an enum is an `enum class` with
a zero that means "none" or "not known", and a number that was not told is -1.

`MapDetail` holds one such struct, or nothing:

- `get<T>()` gives a pointer to the part, and null for an empty detail and for one of another type, never a struct of zeros.
  Not of a temporary (`hub.map(m).detail.get<T>()` does not build): the pointer would outlive it. Name the map first.
- `partOf<T>(detail)` gives the part, or a `T` of defaults (a function-local static), for a view that shows the values of a
  part without a null check; not of a temporary either.
- `edit<T>()` gives the part to change in place, for code that builds a map step by step. It copies first when the part is
  shared; an empty detail becomes `T{}`. A part of another type is a fault of the caller (`Q_ASSERT`) and is replaced by `T{}`.
  As every change of an object, on one thread at a time; copies of it may be read and dropped on other threads meanwhile.
- A copy costs one reference count, also from another thread (the worker of BitTorrent posts its maps).
- `==` compares the pointer, then the type, then the part member by member.

`MX_MAP_FIELDS(Type, members...)` stands at the end of every struct and names each member once (at most 32). It gives
`fields()`, `==` and `!=`. The build stops when a member is missing from the list ("a member of this struct is missing from its
MX_MAP_FIELDS") and when one is named twice ("... is named twice ...": the macro also makes the member pointers, and two of them
must not be equal), so no member can be left out of the comparison the hub uses to skip maps that did not change. The check runs where a `MapDetail`
is made from the struct, so a part nobody compares by hand is checked too. `NetworkMap` compares every member but `taken`.

What a part may hold: numbers, `enum class`, `bool`, `QString`, `QByteArray`, `QList`, `std::array`, plain structs with
`MX_MAP_FIELDS` (`kadmap::Zone`, `btmap::Table`, `i2pmap::Router`), and `MapReason` ([map_reason.h](../../../src/api/mx/maps/map_reason.h):
a text of the program with its values, equal when its English is). The build stops on a C array (use `std::array`), a
bit-field, a reference or const member, a constructor, a private member, a virtual function, a base class, and on any other
type (`QVariant`, `QHash`, `QDateTime`). It cannot see a pointer, which would compare addresses: parts have none. `slots`,
`signals`, `emit` and `foreach` are macros of Qt and are no names for members.

The type of a part is told apart by the address of a function-local static (`MapDetail::keyOf<T>()`). It is not `const`, so
that a linker that folds equal read-only data (`/OPT:ICF`) cannot give two types one address. There is one per type only while
every library of the program is a static one. `src/api/CMakeLists.txt` stops the configuration when a library of the tree that
links one of ours is a shared one; it is a first net with holes (a shared library that links `$<BUILD_INTERFACE:mxapi>`, or
compiles `network_map.cpp` itself, passes it). The rows `oneKeyInEveryLibrary` (parts made in another library) and
`everyTypeHasAKeyOfItsOwn` (no part is read as another type) of `tst_network_map` check the program as it is linked.

### Which map

```cpp
enum class MapId : int { None = 0, /* 1 to int(LastNet): the map of that Net */ I2p = 100 };
```

`mapIdOf(Net)` gives the map of a network (`Net::Unknown` gives `MapId::None`), `netOf(MapId)` the way back, and
`mapName(MapId)` the name for the log. I2P is a service of OctoMX and no `Net`, so it has a value of its own. The hub sets
`NetworkMap::id`.

### Limits

In [map_limits.h](../../../src/api/mx/map_limits.h):

| Limit | Value | Of what |
|---|---|---|
| `kMapMaxNodes` | 2,000 | nodes of one map; the rest is counted in `nodesLeftOut` |
| `kMapMaxSteps` | 500 | steps of one run; the rest is counted in `stepsLeftOut` |
| `kMapUserRuns` | 5 | searches of the user a network keeps |
| `kMapOwnRuns` | 20 | runs the program made by itself, kept while the map is watched |
| `kMapMaxRuns` | 25 | runs of one map |
| `kMapTextMax` | 200 | UTF-16 code units of a text |
| `kMapMaxCounters` | 12 | counters of one network |
| `kMapMaxList` | 2,000 | entries of a list inside a part |
| `kMapMaxBytes` | 1,024 | bytes of a byte array inside a part |

`mapText()` makes a text of others (a name, a program, a file, the words of a search) one a row of one line can show. The
whole rule is at its declaration; in short:

- Goes: control characters and line breaks; every format character (the marks that turn the direction of a text, zero width
  spaces, the soft hyphen, the tag characters, an interlinear annotation with its words) but U+200C and U+200D; private use
  characters; noncharacters; a surrogate without its other half.
- U+200C and U+200D (Persian and the scripts of India inside a word, emoji sequences) stay after a letter, digit, symbol or
  mark when one follows, and after a mark (a virama) also at the end of a word (the chillu letters of Malayalam).
- At most 4 combining marks (Mn, Me) on a character (Vietnamese needs 2, Thai 3, Hebrew with points and accents and the
  scripts of India 4); a mark with no character before it goes.
- Every space becomes a plain one, at most one in a row, none at the ends.
- Characters this Unicode version does not know yet stay: they are the letters and emoji of a newer one.
- At most `kMapTextMax` UTF-16 code units, cut between two characters as the user sees them (`QTextBoundaryFinder`), never
  inside a pair of surrogates or an emoji sequence.

A text that follows the rule comes out unchanged and is not copied; `isMapText()` checks without building anything (an ASCII
text in one pass).

A plugin builds no more than the limits and counts what it leaves out. Which nodes stay is up to the network, for example the
closest ones. The view says what is left out (`2 000 of 4 310 shown`). `clampToLimits(NetworkMap &)` cuts every map the hub
reads, whatever the plugin built: nodes and steps over the limits (counted in `nodesLeftOut` and `stepsLeftOut`), the oldest
runs over `kMapMaxRuns`, and then every text, byte array and list of the common part and of every part, member by member
through `MX_MAP_FIELDS`: a text that does not follow the rule of `mapText()` (too long, or a character it does not keep)
through it, a byte array to `kMapMaxBytes`, a list to `kMapMaxList` entries. A map within the limits is neither changed nor
copied. The writer of each network bounds its own texts and lists by what they mean and counts what it leaves out where a view
shows the list (`ed3kmap::kMaxFiles`, the buckets of `btmap::Table`). The cut inside a part is only the net under a writer that
forgot: it counts nothing (no part has a member for it, and a text cut short shows that it is), and the hub logs once per map
that a map needed it.

### The clock

Every time in a map is a point in time of the wall clock, ms since 1970 (`QDateTime::currentMSecsSinceEpoch()`), and 0 means
not known. A length of time is named `...Ms` and is never a point in time. A map holds no age: an age changes every second
and would make every map a changed one. A plugin on a monotonic clock notes the wall time when a thing happens, or converts
with one offset kept while the program runs (`KadNode::traceStart()`), so that a map in which nothing happened is equal to the
one before. Two members have another clock, and their comments say so: `ed2kmap::Node::lastStatusAnswer` (in steps of whole
seconds) and `octomxmap::Node::onlineSince` (the clock of the other user).

A view works out an age as `now() - time`: `NetworkView::now()`, `NetworkView::ageText(when)` and `durationText(since)`
([network_view.h](../../../src/ui/pages/maps/network_view.h), built on `mapclock::ageText(now, when)` of
[map_clock.h](../../../src/ui/pages/maps/map_clock.h)). A view reads no clock of its own.

**Pause:** while a tab is paused, every age on it stands still. Its `now()` is the moment Pause was pressed
(`NetworkTab` calls `NetworkView::setPausedAt(ms)`, and `setPausedAt(0)` when it goes on), on every tab the same; live, it is
the wall clock (`mapclock::wall()`). It is not the `taken` of the map on the screen: the hub passes on only a changed map, so on
a quiet network `taken` can be minutes old. When Pause is pressed the view draws every canvas once more, and the tick stops.

**The one tick:** the map does not change by the clock alone, so a word that follows from `now()` (a Kad step silent 10 s after
it was asked, an ed3k check due, the Web day moving on, the Soulseek server as the sender for a minute, a BitTorrent node old
after 15 minutes, the HTTP `retry in` seconds) is worked out when the view draws. Once a second, while the tab is on the screen
and not paused, the base draws the list again, calls the view's `clockMoved()` (for words outside the pictures, such as a
caption) and draws again every canvas the view gave to `drawWithClock()`. Such a word so changes within a second of its time,
without a new map, and stands still while the tab is paused.

### Runs

The counts of a run have one meaning on every network: `asked` is the number of nodes the request went to, `answered` the
number of nodes that answered at least once, and `stepsLeftOut` the number of nodes of the run that are not among the steps
(over `kMapMaxSteps`, or not recorded). Each counts a node once, whatever it sends, and the nodes left out too.

`MapSteps` ([map_run_log.h](../../../src/api/mx/map_run_log.h)) is the path of one run, a step per node:

- `heard(node, at, from)`, `ask(node, at)` and `answer(node, at)` return the step, or null for a node left out (counted all the
  same). A node asked or answering is heard of then if not before; `asked` and `answered` of a step are the first times. The
  The pointer stays valid as long as the `MapSteps` (the steps are kept in a `std::deque`); `steps()` gives them to change,
  not to add to, and turns into a `QList<MapStep>` copy where one is wanted.
- `knows(node)`, `step(node)`, `steps()`, and the counts `asked()`, `answered()` and `leftOut()` (nodes seen that are no step).
- `writeTo(MapRun &)` puts the steps and the three counts into the run.
- At most `kMapMaxSteps` steps, and at most `MapSteps::kMaxNodes` (5,000) nodes told apart in one run, so that a flood of
  answers costs no more memory. After them nothing more is counted, and the counts mean "at least". Nodes are told apart by a
  64-bit hash of their text, so 5,000 of them cost about 100 KB whatever their names.

`MapRunLog(keep = kMapUserRuns)` keeps the user's last runs, the newest first: `start(id, subject, at)` (the subject through
`mapText()`; a run of the same id is replaced, the oldest over `keep` goes), `run(id)`, `steps(id)`, `end(id, at)` (once, at
least 1 ms after the start), `forget()`, `isEmpty()` and `runs()` (with their steps and counts). The pointers of `run(id)`
and `steps(id)` stay valid until that run is started again, goes over `keep` or is forgotten.

eD2k (`SearchRecorder`), Gnutella (`MapSearches`), Rats, Soulseek and Web keep the user's searches in a `MapRunLog`. Kad's
`LookupTrace` keeps the path of one lookup on a `MapSteps`, and `KadNode` keeps the runs of the user and its own. A run of
BitTorrent has no steps. ed3k, OctoMX, HTTP and I2P have no runs.

What belongs to one run goes into the run's part (`btmap::Run`, `slskmap::Run::nothingFits`), never into the figures, so that
forgetting the runs forgets it. The user's searches are recorded always, because the map is opened after the search; lookups
the program makes by itself only while the map is watched (`setMapWatched(true)`). `SearchManager::clearHistory()` calls
`NetworkManager::forgetMapRuns()`: `forgetMapRuns()` of every plugin, then `MapHub::forget()`, then
`NetworkService::mapRunsForgotten()`: every time, whether a map is watched or not, so that a tab that holds a map of its own
(paused, or hidden) drops its runs too. The demo core does the same on `clearHistory()`.

### Counters

A network names its counters with an `enum class Counter : quint8 { None = 0, ... }` in its header. `mapCounters()` returns
`mapCounter(<ns>::Counter::X, value, level)`: with `level` the value is a height (nodes), else a sum since the start, and
the history has the difference of two values. `MapCounter::key` is `int` of the enum; a counter with key 0 is ignored.

```cpp
struct MapHistory {
    int    stepMs = 10000;
    QMap<int, QList<qint64>> series;   // by MapCounter::key, the oldest first, all of one length; -1: off or missed
    template<class E> QList<qint64> of(E key) const;
};
```

A view reads `history.of(<ns>::Counter::X)` and draws with `mapdraw::history()` and
`mapdraw::series(<ns>::Counter::X, colorKey, scale)` ([map_draw.h](../../../src/ui/pages/maps/map_draw.h)).
BitTorrent, eD2k, Gnutella, OctoMX, Soulseek and I2P have counters; the hidden identity of OctoMX counts under keys of its own
(`octomxmap::counterOf()`). Kad, ed3k, Rats, Web and HTTP have none.

### The plugin

```cpp
    // [maps-1] the network's map (mx/network_map.h). Every default says: this network has none.
    virtual bool hasMap() const { return false; }
    virtual void setMapWatched(bool on) { Q_UNUSED(on) }       // somebody looks: record what is recorded only then
    virtual NetworkMap networkMap() const { return {}; }       // from memory, a few ms at most; sends nothing
    virtual QList<MapCounter> mapCounters() const { return {}; }   // at most 12, asked every 10 seconds
    virtual void forgetMapRuns() {}                            // the user cleared the search history
    virtual QList<MapNode> mapI2pContacts() const { return {}; }   // its links inside I2P, for the map of I2P
signals:
    void mapReady();       // only from a plugin that gets its map later (BitTorrent's worker)
```

`networkMap()` reads what is there. It must not start a lookup, resolve a name, read a file or send a packet. It does not set
`id` or `taken`: the hub does.

### The core

`NetworkService` ([services.h](../../../src/api/mx/services.h)) has the same with defaults, so the demo core and older tests
compile:

```cpp
    virtual QList<MapId> maps() const { return {}; }                         // those there are
    virtual void watchMaps(const QSet<MapId> &maps) { Q_UNUSED(maps) }       // instead of those named before
    virtual NetworkMap networkMap(MapId m) const { Q_UNUSED(m) return {}; }  // as last read; empty while not watched
    virtual MapHistory mapHistory(MapId m) const { Q_UNUSED(m) return {}; }  // the counters of the last hour
signals:
    void networkMapChanged(mx::MapId m);                                     // at most once a second
    void mapRunsForgotten();                  // the search history was cleared: no map keeps a run, watched or not
    void networkMapHistoryChanged(mx::MapId m);   // mapHistory(m) of a watched map got a value (every 10 s)
```

`NetworkManager` holds `MapHub` ([map_hub.h](../../../src/core/map_hub.h)) with one `Source` per map (`running`,
`setWatched`, `read`, `counters`):

- A map is read once a second, and only while it is watched. A map that becomes watched is read at once.
- A read that takes longer than 20 ms (`MapHub::kSlowMs`) makes that map read every 5 seconds until a read is fast again. The
  log says so each time this changes for a map. A read is the plugin's copy of its own data from memory: a few ms at most.
  The figure is higher than the single digit the hub's own work keeps to (the cut and the comparison of a full map take about
  2 ms), so that a plugin within its budget is never slowed by a busy machine; a sick one costs one read in five.
- Every map read goes through `clampToLimits()` and gets its `taken`. `changed()`, passed on as `networkMapChanged`, comes
  only when the map differs from the one before.
- A map nobody watches is not kept: `map()` is empty for it, and the plugin gets `setMapWatched(false)`. `forget()` drops the
  runs of every kept map, and `NetworkManager` then says `mapRunsForgotten()`, so the words of a search stay nowhere. A network that does not run
  has an empty map.
- `watch()` called from a slot of `changed()` while a watch reads (a tab that closes when its first map comes) is done after
  that watch, and the last one wins: no plugin stays watched that nobody watches.
- The counters of every running network are noted every 10 seconds for the last hour (360 values), so a chart is full when it
  opens: at most 12 series of a network, also when it names other counters at another time (those it names now stay, then
  those silent the shortest time; a series silent for the whole hour goes), a counter with key 0 ignored, -1 for a step the
  program missed and while the network is off. 12 series for each of 11 maps take about 560 KB. `historyChanged()`, passed on
  as `networkMapHistoryChanged`, says a new value of a watched map, apart from `changed()`: a quiet map's chart moves on too.
- `mapReady()` of a plugin makes the hub read that map at once (`MapHub::readNow()`).
- Everything runs on the main thread and in memory. Nothing is written to the disk, and the log gets no content of a map.

### The map of I2P

I2P has `MapId::I2p`. The read of its source is `NetworkManager::i2pMap()`: `I2p::networkMap()`
([i2p_map.cpp](../../../src/api/i2p_map.cpp): `i2pmap::Figures` with the router's `i2pmap::Router`, and the trackers inside I2P
of the settings) and the nodes of `NetworkPlugin::mapI2pContacts()` of every running plugin. It takes only addresses that end in
`.i2p`, whoever hands them over, at most `kMapMaxNodes`, with ids, names and addresses through `mapText()`. `OverlayPlugin` answers for the OctoMX
network; another plugin with links inside I2P adds its own beside them. See [i2p.md](i2p.md).

The local API ([API.md](../../API.md)) has no maps.

### How a network adds a map

1. **The header** `src/api/mx/maps/<network>_map.h`, header only, so no change to CMake. Its comment says what `MapNode::id`,
   `name` and `place`, `MapStep::node`, `from` and `results`, and `MapRun::results` mean on this network. It has the structs
   `Node`, `Step`, `Run` and `Figures` it needs, each member in `MX_MAP_FIELDS`, and an `enum class Counter` when the network
   has counters. Every struct also goes into `MX_EVERY_PART` of
   [tst_network_map.cpp](../../../tests/core/tst_network_map.cpp): the row `everyPartIsListed` reads the headers and fails
   when one is missing.
2. **The map** in the plugin, best in a file `<module>_map.cpp`: `hasMap()` returns true, `networkMap()` fills the common
   members of each node and puts the network's struct into its `detail` (`n.detail = d;`), and the `Figures` into
   `map.detail`. A part that is already in a detail is changed with `detail.edit<T>()` and read with `detail.get<T>()`. A value
   of the engine becomes an enum in a `switch` (`ageOf()`, `kindOf()` in kad_map.cpp). Texts of others go through
   `mapText()`. At most `kMapMaxNodes` nodes are built, the rest is counted in `nodesLeftOut`. Times follow [the clock](#the-clock).
3. **The runs:** the user's searches in a `MapRunLog` (`start()`, then `steps(id)->ask()`, `answer()` or `heard()`, `end()`,
   and `map.runs = log.runs()`), the data of a step through the returned `MapStep *` (`detail.edit<<ns>::Step>()`),
   the data of a run in its `Run`. A path kept apart from the log (Kad's `LookupTrace`) uses a `MapSteps` and
   `writeTo()` or its counts. Lookups of the program itself are recorded only while the map is watched, at most
   `kMapOwnRuns`.
4. **Forgetting:** `forgetMapRuns()` drops every run and everything of a run the plugin keeps (BitTorrent also clears the runs
   of the map it keeps, with the names of the user's torrents, and the lookups its worker remembers). `setMapWatched(false)`
   drops what is kept only for a watcher.
5. **The counters:** `mapCounters()` returns `mapCounter(<ns>::Counter::X, value, level)`, at most `kMapMaxCounters`.
   They count always, as plain numbers.
6. **Links inside I2P,** if the network has them: `mapI2pContacts()` returns nodes with a `.i2p` address and an
   `i2pmap::Node` (`kind` `i2pmap::Kind::Contact`).
7. **The demo** `src/mock/maps/demo_<network>.cpp`, with `DemoNetwork demo<Network>()` in
   [demo_maps.h](../../../src/mock/maps/demo_maps.h): the same parts as the plugin. Random values come from `demo::Dice`,
   addresses from `demo::docAddress(i, port)`, `docHost(i)` and `docAddress6(i, port)`
   ([demo_util.h](../../../src/mock/maps/demo_util.h)): only the ranges for documentation (192.0.2.0/24, 198.51.100.0/24,
   203.0.113.0/24, 2001:db8::/32), names that end in `.example` or `.invalid`, or invented ones. A history has 360 values that
   end at `now`.
8. **The view** `src/ui/pages/maps/view_<network>.cpp` ([building-a-tab.md](building-a-tab.md)): `get<T>()` where an empty part
   means something, `partOf<T>()` where the defaults do; ages with `ageText(when)`; counters with `history.of()` and
   `mapdraw::series()`. A function about a state takes the enum, and a list sorts an enum by `int(e)`.
9. **The tests:** `tests/<module>/tst_<network>_map.cpp` reads the parts with `detail.get<<ns>::Node>()`, compares enums
   with `QCOMPARE`, and builds maps with plain assignments (a brace list with fewer values than members warns:
   `-Wmissing-field-initializers`). It asks the core for `networkMap(mapIdOf(Net::X))` and waits for
   `networkMapChanged(mapIdOf(Net::X))`; I2P is `MapId::I2p`. Reading the map sends no packet. `tests/ui/tst_map_<network>.cpp`
   tests the view with the demo core.

## The window

### Files

```
src/ui/pages/maps/network_view.{h,cpp}   what one network adds to its tab: columns, panes, menu entries
src/ui/pages/maps/map_pane.{h,cpp}       one pane: caption and legend above a canvas or a list
src/ui/pages/maps/map_canvas.{h,cpp}     a black pane that is drawn by a function and knows what is where
src/ui/pages/maps/map_draw.{h,cpp}       dots, axes, lines over time, bars, labels that keep out of each other's way
src/ui/pages/maps/map_clock.{h,cpp}      the one clock of the views, and the words of an age
src/ui/pages/maps/view_<network>.cpp     the panes of one network, and the columns its map adds to the list
```

The tab, its header with `Pause`, its buttons and its list are not part of the map: [tabs.md](tabs.md).

### Watching

A tab watches its network only while it is visible: the page is the current one, the tab is the current one, the window is not
minimised. So at most one network is watched, and none on `Overview`. This is the rule of `NetworksPage::showCurrent()` and
`NetworkTab::watchMap()`. `Pause` keeps the picture as it is and stops watching.

### Drawing

- `MapCanvas` calls a painter with the map and the size, and keeps the picture. It is drawn again when the map, the size, the
  theme or the scale changes and not when the mouse moves. What the mouse is over is drawn on top.
- The painter also gives the areas of what it drew, with the node's `id`. The canvas uses them for tool tips and clicks.
- **No motion.** Nothing flies, pulses or glides. A picture changes once a second at most, and a node stays where it is while
  it is there: its angle comes from its `id` or `place`, never from its row number.
- Labels: the largest and the selected nodes first, a label that would cover another one is left out. The tool tip has every
  name. A label is written on a patch of the background (`mapdraw::Labels`), so a line drawn before it does not cross its
  words; a picture with thousands of small dots (the BitTorrent ring) writes its labels without the patch.
- Counted words follow the plural of the language: `%n` for a small count, `%1` with the count as the plural's number for a
  large one written with separators, and two counted nouns are two texts joined by one template
  ([map_words.h](../../../src/ui/pages/maps/map_words.h)).
- All sizes go through `S()`, all colours through existing keys, so every theme and the user's own colours work:

| Meaning | Colour key |
|---|---|
| Background, text, grid | `colors/graphBackground`, `colors/graphText`, `colors/listGrid` |
| Good, linked, answered | `colors/available` |
| Waiting, checking, you | `colors/transferConnecting` |
| Failed | `colors/transferError` |
| Known only, others | `colors/transferComplete` |
| Not used, silent | `colors/inactiveText` |

- Every state also has a word in the list, and in a picture with three or more states a shape (full, ring, square), because
  green and red look alike to some people.

### Picture and list belong together

A click on a dot selects the row, a double click also puts the keyboard on the list, and a click on a row marks the dot with a ring. The menu is the same in both: what the
tab offers for that kind of node (`Connect`, `Disconnect`, ...), `Copy Address`, `Copy ID`, `Hide Addresses`, `Save Picture...`.
`Hide Addresses` replaces addresses and IDs of others and of the user in the whole view, also in tool tips.

### When there is nothing to show

| State | The view says |
|---|---|
| Network switched off | `Kad is switched off.` The header above has the switch |
| Connecting | The picture with what is there, and the status text of the network |
| Connected, no search yet | `Search for something: the map shows who answers.` |
| The core has no map for it | The tab has its list only, over the full height |

### Settings

`ui/networkMapHideAddresses`. Which tab is shown is kept by the page (`ui/networksTab`, [tabs.md](tabs.md)).

### Texts

About 150 new texts in seven languages. Legends are the problem: a caption and its legend share one line, and German needs
more room than English. When they do not fit, the legend goes to a second line. `tests/ui` checks every view with the fit
detector (`kit/fit_check.h`).

## Demo core

`src/mock/maps/demo_<network>.cpp` gives one map per network with invented data, the same at every start with `--demo-frozen`.
Addresses come from the ranges for documentation (192.0.2.0/24, 198.51.100.0/24, 203.0.113.0/24), names of files are free
works. The screenshots of the documentation are made from it.

## Privacy and safety

- **Nothing on disk.** Maps, runs and history live in memory. Nothing of them goes to the log or into a problem report.
- **Words of others** (their searches on Gnutella, Soulseek, OctoMX, Kad) are counted. The map types have no member that
  could carry them.
- **Names and programs of others** are text from strangers: plain text of one line through `mapText()` (no character that
  hides or turns words, no flood of marks), at most 200 UTF-16 code units.
- **Numbers of others** (how many torrents a Rats peer has, how many users a server has) are claims. The size of a dot has an
  upper limit, so a wild claim cannot cover the picture. The tool tip says `says it has`.
- **I2P only:** while the OctoMX network runs hidden, its map shows the hidden identity and its links and nothing of the open
  one.

## Risks

| Risk | Answer |
|---|---|
| The window stutters with a large table | Limits, one read a second, drawing measured in a test, slower reads when one takes over 20 ms |
| A map tells something wrong | Each network's file lists what is known, claimed and not known; tests with a recorded state |
| Counters in hot code cost speed | Plain numbers in memory, no locks, no strings; measured for eD2k and BitTorrent |
| Eleven maps to keep working | One common part, one header of typed parts per network, one canvas; a view is one file |

## Tests

- `tests/core/tst_map_hub.cpp` with `fake_plugin.h`: nothing is read while nobody watches; changes only; history with a gap;
  the slow-read rule; `SearchManager::clearHistory()` to the end (the plugins forget, the hub forgets, then
  `mapRunsForgotten`, also when no map is watched); `networkMapHistoryChanged` of watched maps only; a clock set back; a watch from
  a slot of `changed()`; the links inside I2P through `mapText()`.
- `tests/core/tst_network_map.cpp`: every part of every network is listed and checked; `MapDetail` and `partOf()`, `clampToLimits()`
  within and over the limits, also inside the parts; the rule of `mapText()` with real names of ten scripts; `MapSteps` and
  `MapRunLog`; `MapId`; one key per part in every library, and no two parts with one key.
- Each network's own tests: a state is made with the module's test means, then `networkMap()` is compared. **One check they
  all have:** no packet leaves while a map is read.
- `tests/ui/tst_map_<network>.cpp`: every view with the demo core at 100, 125, 150 and 200 %, in all themes; click in picture and
  list; `Pause`; `Hide Addresses` leaves no address in any text; empty maps; 2,000 nodes drawn within 30 ms on the test
  machine.

## Steps

The tabs come before all this ([tabs.md](tabs.md#steps)).

1. Types, plugin calls, `MapHub`, demo maps, canvas, Kad and eD2k.
2. The other networks in the order of the [overview](README.md#order).
3. `Save Picture...` and the shapes for colour-blind users, if they did not fit into step 1.
