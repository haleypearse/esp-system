# Telemetry and device services — architecture proposal

**Status:** Exploratory RFC. No public API, persistent record format, partition layout, or retention policy is frozen by this document.

## 1. Purpose

ESP System should grow from an OTA/connectivity library into a reusable device-services layer. Applications supply domain-specific measurements, events, controls, and policies; the shared layer provides common infrastructure for:

- persistent telemetry and event history;
- timekeeping and acquisition timestamps;
- retention, aggregation, compaction, querying, and export;
- system diagnostics and support bundles;
- power-aware scheduling and sleep coordination;
- transport-independent store-and-forward synchronization;
- OTA eligibility and maintenance policy for intermittently connected devices;
- local resource arbitration and distributed coordination of time-bounded operations.

The cold-storage controller is the first test application. A multifunctional solar lamp is a second, materially different test case: it may be battery-powered, sleep for long periods, act as a light and environmental/motion sensor, and synchronize only when a gateway or parent is available.

This is not a proposal to move application control loops or sensor drivers into ESP System.

## 2. Design boundary

| Concern | ESP System | Application |
|---|---|---|
| Device identity, firmware metadata, reset/wake diagnostics | Common implementation | Supplies product/hardware identity |
| Clock source, UTC timestamps, time quality | Common service | Supplies domain schedule assumptions |
| Telemetry storage and event journal | Common implementation | Defines series and emits observations/events |
| Retention and aggregation engine | Common policies and merge machinery | Selects series-specific aggregation semantics |
| Sensor acquisition | No | Yes |
| Measurement meaning, units, calibration and quality | Stores metadata | Defines and reports it |
| Control algorithm and actuator policy | No | Yes |
| Power/sleep coordination primitives | Common optional service | Requests sleep and supplies safety/energy policy |
| Resource leases and coordinated operations | Common local arbitration and protocol-independent coordination primitives | Defines participants, timing, resources and safety criteria |
| Network transports and store-forward queue | Common interfaces and adapters | Selects transports and application payloads |
| Application dashboard | Generic viewer/API may be provided | Defines application-specific presentation |
| OTA installation, rollback and health framework | Common mechanism | Supplies safe-update and health predicates |

System services should be optional and independently configurable. A minimal application should not pay the flash, RAM, or power cost of telemetry, Zigbee, or deep-sleep policy that it does not use.

## 3. Telemetry model: extensible semantics, compact storage

### 3.1 Do not freeze the on-flash format yet

Design the API and semantic model before committing to bytes on flash. Keep the in-memory API typed and reasonably stable, but allow the persistent encoding to evolve through explicit format versions.

Avoid both extremes:
- a fixed, application-specific C++ struct that changes whenever a project adds a metric;
- an elaborate general database or dynamic object model that consumes excessive RAM, flash, and implementation effort.

A likely direction is a small common record envelope plus a registry of application-defined series and typed record payloads. On-flash blocks can later use compact integer encodings and optional tagged fields. Unknown optional fields should be skippable; incompatible changes need an explicit format version and recovery policy.

Series IDs must be stable for the lifetime of a stored dataset. The series registry records their definitions and schema version. Renaming a display label should not silently change a series identity.

### 3.2 Series descriptors

A series descriptor should be able to describe:
- stable ID, human-readable name, description, and unit;
- value type: floating-point/scaled numeric, signed/unsigned integer, boolean, enum, counter, or another explicitly supported type;
- semantic kind: gauge, state, cumulative counter, rate, event-like observation, or distribution;
- sampling expectations and whether observations are event-driven;
- source identity and optional calibration/provenance metadata;
- quality interpretation and optional reported uncertainty;
- aggregation policy and whether gaps or held values are meaningful.

Do not store long strings in every sample. Keep descriptors in a versioned registry; data records refer to compact IDs.

Applications may register and update descriptors. Schema changes must not reinterpret old data silently. A unit or calibration change may require a new series ID or an explicit descriptor version and conversion rule.

### 3.3 Observation envelope

An observation should conceptually distinguish:
- acquisition time: when the physical quantity was measured;
- logging/acceptance time: when the application decided the observation was due for retention;
- storage time: when the persistent write completed;
- value and data type;
- quality flags (valid, suspect, stale, estimated, saturated, sensor fault, etc.);
- optional source-provided uncertainty;
- optional sequence number or source timestamp for duplicate detection.

These are semantic requirements, not a final binary struct. The normal case can omit fields that are derivable or unnecessary.

For intermittent sampling, a repeated cached value is not a new observation. The storage API should identify duplicate sequence/timestamp pairs. If a value is held for display or control, its age should remain explicit; visualization must not draw a held value as if it were newly measured.

### 3.4 Aggregates and uncertainty

Aggregates must retain mergeable sufficient statistics rather than just averaging already-averaged values.

Candidate numeric statistics include:
- observation count and valid/invalid counts;
- first and last values/times;
- minimum and maximum with timestamps;
- mean and a numerically stable variance accumulator (for example count, mean, and M2);
- optional time-weighted integral/mean for irregularly spaced observations;
- time coverage, maximum gap, and data-quality counts;
- uncertainty metadata where supplied.

Standard deviation of observed readings describes variation in the observations. Instrument measurement uncertainty describes knowledge of the true value. They are different quantities and must not be merged or labelled as one another.

If uncertainty is supplied per observation, preserve its provenance and meaning (standard uncertainty, confidence interval, accuracy bound, etc.). Unknown uncertainty remains unknown, not zero. Aggregation must not imply independent errors when calibration bias or other systematic errors are shared.

Aggregation should be type-specific:
- temperature/voltage/current gauges: mean, min, max, variance, first/last, sample count, coverage;
- boolean states: time-in-state/duty fraction, transitions, longest on/off run;
- counters: first/last and delta, with reset/wrap indication;
- enumerated states: duration/count by state and transition counts;
- event streams: preserve exact timestamps and typed event details.

A generic statistics container should not force every type to provide every statistic.

### 3.5 Retention tiers and age-based compaction

A configurable age-based hierarchy is preferred to a single destructive half-life operation. Pair adjacent compatible time buckets, preserving mergeable statistics and exact event times.

An illustrative policy—not a default commitment—could retain raw observations for recent hours, one-minute aggregates for the next few days, five-minute aggregates for the following week, and coarser aggregates for the rest of a 30-day window.

The exact horizons, bucket widths, and storage quotas should be established by measurement on 4 MiB and 8 MiB targets.

Preserving min/max and variance keeps excursions and variability visible but cannot reconstruct the exact frequency, phase, or reaction time of an oscillation. Consider retaining short raw windows around significant events (pre-trigger and post-trigger buffers), and preserve event timestamps exactly for the retention period.

Retention must be power-fail safe. Compaction should write and verify a new block/index before reclaiming its source. An interrupted final record should be detectable by length, CRC, and format-version checks. Never silently format the telemetry partition on boot. Expose storage usage, oldest retained time, dropped-record counts, and compaction errors.

Do not use NVS as a high-rate history store. NVS is suited to infrequently changed settings; use a dedicated data partition, filesystem, or append-oriented partition design for telemetry. See Espressif's [filesystem and NVS considerations](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-guides/file-system-considerations.html).

## 4. Query API and visualization

The query API is important enough to design alongside the write API. It should operate on time ranges and series IDs, independent of the underlying storage format.

### 4.1 Candidate application-facing API

The first stable contract should be a small in-process API, not an HTTP handler or storage-specific API. Conceptually it needs only:

- register or update a series descriptor;
- append a typed observation;
- append a typed event;
- query a bounded time range;
- inspect storage and retention health;
- configure a retention profile or per-series override.

Names and exact C++ types are deliberately provisional. Applications should submit observations only when a new acquisition exists, and the store should reject or deduplicate repeated source sequence/timestamp pairs. Event append should support immediate persistence for important transitions, while normal observations may be buffered and committed in blocks.

The contract should make acquisition time, clock quality, monotonic time, quality flags and optional source-reported uncertainty expressible without requiring every record to carry every field. A device that has not acquired UTC time must still be able to record monotonic timestamps associated with a boot/session identifier; later clock synchronization can provide a mapping without pretending that the original wall-clock time was known.

### 4.2 Candidate HTTP query surface

The device's HTTP layer should adapt the in-process API rather than own the store. A versioned route family is a sensible first convention:

- `GET /api/v1/telemetry/series` — descriptors and schema versions;
- `GET /api/v1/telemetry/query` — selected series over a bounded time range;
- `GET /api/v1/telemetry/events` — exact event records over a range;
- `GET /api/v1/telemetry/storage` — capacity, retention, gaps, dropped records and errors;
- `GET /api/v1/telemetry/export` — CSV or JSON export of a selected range.

A query should accept start/end timestamps, series IDs, resolution preference (raw, aggregate or automatic), and a maximum point budget. It should return the actual resolution, returned count, time coverage, known gaps and truncation state. The URL/API version and persistent storage format version are separate concerns; neither should be coupled to a C++ ABI.

The application dashboard may expose same-origin routes on its own server and delegate them to the shared query service. The ESP System management server may provide a generic viewer, but dashboards should not need cross-origin access to a different port.

### 4.3 API request and action diagnostics

API request metadata is useful telemetry in its own right. The common layer can record route template, method, response status, duration, request/correlation ID, and selected sanitized query parameters. Application routes can additionally record consequential actions such as a control-mode change or configuration update, including validation outcome and a safe summary of the change.

Do not record authorization headers, passwords, tokens, Wi-Fi credentials, or arbitrary request bodies by default. Request logging should be configurable and rate-limited so polling dashboards do not flood the event journal. The goal is to explain what the device was asked to do and how it responded, not to create a packet capture.

Candidate operations:
- list series and their descriptors;
- query a time range for selected series;
- request target resolution or maximum points;
- request raw, aggregate, or automatic resolution;
- query events in a time range;
- export a range as CSV or JSON;
- inspect storage health and retention statistics.

A range query should report the actual resolution used, returned point count, time coverage, truncation/overflow state, and known gaps. It must never silently replace missing intervals with interpolated measurements.

A graph request should send start/end UTC timestamps, selected series, a point budget, and a resolution preference. The server should downsample to a bounded result, preserving min/max envelopes and event locations. The browser should not download a month's raw data to draw a few hundred pixels.

The system management interface on port 8080 could provide a generic telemetry/event viewer. An application dashboard on port 80 can query the same service through an application-owned same-origin route or a shared in-process interface. Do not create a dependency on a public CDN for core UI assets; local operation must work without Internet access. A charting library, if used, should be bundled with the firmware or served locally.

### 4.4 SQLite-backed persistence prototype

SQLite is now the preferred first database prototype because it provides a mature relational model, indexes, transactions and familiar SQL query syntax. This is a prototype preference, not yet a production dependency or a frozen schema. Keep a backend-neutral `TelemetryStore` interface and a typed in-process API; SQLite is one implementation behind that boundary.

Use a small set of generic tables rather than one table per application or sensor:

- `series`: stable ID, machine key, descriptor version, value type, semantic kind, aggregation policy, display label, unit, source and optional metadata;
- `numeric_observations`: floating-point gauges and real-valued readings;
- `integer_observations`: integer readings and cumulative counters;
- `state_transitions`: boolean or enum values recorded when they change;
- `events`: structured system/application events with severity, code, source and optional payload;
- `log_entries`: operational diagnostic messages, with separate level/rate/retention policy;
- `clock_anchors`: monotonic-to-UTC mappings and uncertainty for periods when UTC was not yet available;
- `schema_migrations`: database schema version and migration history.

A cold-storage temperature and a solar-lamp panel temperature use the same numeric table, distinguished by `series_id`. Do not create one table per product, sensor, metric or application. The provisional DDL is in [the SQLite schema prototype](sqlite/telemetry_schema_prototype.sql), with implementation caveats in [the SQLite storage evaluation](SQLITE_STORAGE_EVALUATION.md).

Keep the frequently queried values and dimensions in typed columns: series ID, acquisition timestamps, boot ID, source sequence, numeric/integer/state value, quality, uncertainty, severity and event code. Use nullable JSON text only for optional extension data: series metadata, uncommon acquisition-specific fields, event payloads and log context. This gives applications somewhere to add infrequent fields without making JSON the primary representation or requiring a core-table migration for every extra property. JSON remains opaque text in the first prototype; do not depend on JSONB or SQLite JSON functions until the selected SQLite build is known to include them.

The observation tables should preserve both monotonic time and boot identity, with nullable UTC. Monotonic time is not comparable across boots. A clock anchor can later map a monotonic interval to UTC without falsifying the original acquisition timestamp. A partial unique index on `(series_id, boot_id, source_sequence)` can reject duplicates when a source sequence exists; cached readings without a new acquisition sequence must not be appended as new samples.

The query layer should convert bounded API parameters into prepared statements with bound values. Do not expose arbitrary SQL through HTTP or require application code to know the database schema. Keep aggregation semantics in the portable telemetry core: ordinary SQL `AVG()` is not a replacement for mergeable variance, min/max timestamps, irregular-sampling coverage, quality counts or type-specific state/counter aggregation.

Start with one serialized database owner, prepared statements and short batched transactions. Test rollback-journal mode first. Do not enable WAL until the selected VFS has demonstrated correct locking and shared-memory operations; WAL introduces additional files and checkpoint/recovery behaviour. Validate SQLite sync calls, cache limits, commit latency, write amplification and reset/power-loss recovery through the actual LittleFS layer. Database migrations must be transactional and must never silently format the filesystem after a mount or integrity error.

There is a current build-compatibility constraint. The repository's production PlatformIO template uses `espressif32 ^6.12.0` with `framework = arduino`, which selects Arduino-ESP32 2.0.17 based on ESP-IDF 4.4.7; the newer `chunlinboss/esp_sqlite3` component requires ESP-IDF 5.5 or later and is not a drop-in dependency for that build. It is a third-party component hosted in the Espressif Component Registry, not an ESP-IDF core component.

A matched upgrade candidate now exists: the community-maintained Pioarduino platform `55.03.313` pairs Arduino-ESP32 3.3.13 with ESP-IDF 5.5.6. An isolated probe on branch `spike/sqlite-component-platformio8` tests that toolchain with the SQLite component and `joltwallet/littlefs` VFS, without changing production firmware configuration. Pioarduino is not the official PlatformIO Espressif32 platform; adopting it would be a separate framework migration affecting the full System/application codebase. The detailed compatibility findings and fallback choices are in [the SQLite storage evaluation](SQLITE_STORAGE_EVALUATION.md). Do not upgrade the Arduino core or ESP-IDF as an incidental part of telemetry work; require a separate build and hardware validation.

The existing partition layouts imply two distinct product profiles. The 4 MiB profile has a 128 KiB filesystem and should be treated as a small log/ring-buffer target, not the initial target for a useful SQLite history. The 8 MiB profile has a 1.5 MiB filesystem and larger OTA slots; use it as the first target for the SQLite storage benchmark, after confirming the physical flash capacity and maximum application image size. Preserve a filesystem reserve for the rollback journal, compaction and recovery. The nominal partition size is not all safely usable database space.

## 5. System events and diagnostics

ESP System should emit common events into the same time-indexed history:
- boot, reset cause, brownout/watchdog and wake reason;
- uptime checkpoints and firmware/build identity;
- Wi-Fi/other transport connect, disconnect, RSSI/link quality, suspend/resume;
- OTA check, candidate, deferral, installation, rollback and health result;
- clock synchronization and time-quality changes;
- storage mount, write, recovery, compaction and capacity warnings;
- power-mode transitions and reasons.

Applications add domain events: compressor transition, condenser trip, sensor failure, lamp activation, occupancy event, charge/discharge threshold, etc.

A support bundle can later combine firmware metadata, recent system events, reset diagnostics, telemetry health and application-selected diagnostic details. Never log secrets or credentials.

## 6. Solar-lamp use case: power and networking are foundational

A multifunctional solar lamp is not simply a small always-on Wi-Fi controller. Candidate series include panel voltage/current/power, battery voltage/current/state-of-charge estimate, charge-controller state, enclosure/LED-driver temperature, ambient lux, presence/motion, LED current/PWM/dimming state, and energy consumed/harvested. Events include illumination transitions, occupancy, charge/discharge thresholds, low-battery load shedding, sensor faults, and network synchronization.

This suggests several reusable system directions.

### 6.1 Power-aware lifecycle service

Provide common primitives for active, idle, light-sleep and deep-sleep states; wake reason capture; scheduled wake deadlines; peripheral/radio coordination; and safe transition hooks.

Applications own the policy: what may be switched off, what minimum battery reserve is required, whether a motion event justifies waking, and which loads to shed. ESP System coordinates and reports the lifecycle; it does not decide how bright a lamp should be.

ESP32-C6 supports timer and GPIO wake sources. In deep sleep most digital peripherals and CPU state are powered down, so boot-style restoration is required. Wi-Fi and Bluetooth connections are not maintained through deep sleep. Light-sleep preserves more runtime state, and ESP-IDF power management can coordinate dynamic frequency scaling and automatic light sleep. See [ESP-IDF sleep modes](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/system/sleep_modes.html) and [power management](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/system/power_management.html).

### 6.2 Energy-aware maintenance and OTA

Add an application-supplied update-eligibility policy: minimum battery reserve, external power/charging state, safe load state, temperature bounds, or operator-approved maintenance window. An update that is available but currently unsafe should be deferred and reported, not repeatedly attempted.

An OTA lifecycle should tolerate intermittent connectivity, schedule windows, and enough time to complete transfer, verification, installation, reboot and health confirmation. Delta OTA over a constrained transport may be useful later; it should not be mixed into the first telemetry implementation.

### 6.3 Store-and-forward, not permanent connectivity

A sleepy node can collect observations locally, then batch-send them when a gateway or parent is available. Records need stable device identity, sequence numbers, UTC time where known, and a monotonic fallback when wall-clock time is unavailable. The receiver should deduplicate batches and acknowledge accepted sequence ranges.

Do not assume the node can provide a continuously available web dashboard while in deep sleep. A mains-powered gateway or another always-on node may provide the user interface and aggregate history.

### 6.4 Transport and mesh roles are distinct

Keep telemetry independent of Wi-Fi, BLE, Zigbee, Thread, or a future transport. The current UpdateSource seam is a useful pattern, but the whole current System profile remains Wi-Fi-oriented; a Zigbee update source alone would not make a Zigbee-only device profile.

For Zigbee, distinguish always-on routers from sleepy end devices. Espressif's Arduino Zigbee documentation recommends router role for mains-powered devices and identifies the end-device role as typical for battery-powered devices that can sleep. A sleepy end device needs a parent and keep-alive/polling policy; it should not be treated as a mesh router. See [Arduino-ESP32 Zigbee roles](https://docs.espressif.com/projects/arduino-esp32/en/latest/zigbee/zigbee_core.html) and the [ESP Zigbee SDK sleepy-device FAQ](https://docs.espressif.com/projects/esp-zigbee-sdk/en/latest/esp32c6/faq.html).

This suggests a likely lamp topology: some mains-powered gateway/router lamps, plus battery-powered sleepy sensor/lamp nodes. Router duty should not be enabled merely because every lamp has a radio.

### 6.5 Energy-aware telemetry

A low-power device should batch flash writes and network transfers, keep a small local queue, and flush when the energy/network budget allows. Event-triggered samples can temporarily increase resolution around interesting changes. A policy may reduce ordinary sampling under low battery while preserving safety-critical fault and cutoff events.

### 6.6 Cooperative device fabric and coordinated operations

The higher-level goal is not merely a radio-quiet function. ESP System should make it possible for independently running devices—with different application firmware but compatible system contracts—to cooperate as one logical instrument or machine when useful. A powered node may be a coordinator, but coordinator status should be a lease or elected role rather than a permanent hardware identity.

Each node should be able to advertise a versioned set of capabilities and resources: for example, microphone capture, temperature measurement, illumination, radar sampling, local history, or relay control. A coordinator can discover eligible nodes, form a group or temporary ensemble, request an operation, collect acknowledgements and results, and expose a combined view with provenance. Group membership should be dynamic; a logical instrument can consist of different physical nodes at different times.

This suggests a distinction between:
- **Physical device identity:** the durable identity and firmware of each node.
- **Capability identity:** the operation or service a node currently offers, including version and constraints.
- **Logical group/instrument identity:** a persistent or temporary collection of nodes and capabilities.
- **Operation identity:** a single coordinated activity with participants, schedule, parameters and results.

The common layer should provide discovery, capability descriptions, group membership, request/response and publish/subscribe primitives, bounded operation leases, time-quality reporting, and provenance. Applications define what the capabilities mean and whether a requested operation is safe. The coordinator proposes work; a participant retains the right to refuse it based on its local safety, energy, resource or firmware state.

A coordinator role can be preferred on mains-powered nodes, but should support lease expiry, handover and fallback. A partitioned network must not leave two coordinators believing they own the same exclusive operation. Use operation IDs/generations, lease expiry, idempotent commands and explicit commit/cancel outcomes. The first implementation need not solve general distributed consensus; it should make authority and failure modes explicit and use one coordinator per group/operation with a bounded lease.

Time synchronization, data synchronization, and operation coordination are related but distinct services:

- **Clock synchronization** establishes UTC/monotonic-time relationships and reports clock quality or uncertainty.
- **Data synchronization** transfers stored observations/events and deduplicates acknowledged sequence ranges.
- **Operation coordination** arranges for multiple devices to perform, suspend, or avoid an activity during a shared time window.

ESP System should eventually provide a transport-independent coordination model rather than hard-code a Wi-Fi mesh protocol into the telemetry store. Useful operations include a shared sensor-capture window, a radio-quiet interval for radar/CSI-style measurements, exclusive access to a shared resource, or coordinated power/load transitions.

A candidate model is a time-bounded resource lease:

- An operation has a unique ID/generation, owner, resource set, participant set, priority, deadline, planned start, duration, and required clock-uncertainty bound.
- Participants first prepare and acknowledge that they can comply. The coordinator commits the operation only when the required participants or quorum have acknowledged.
- Each participant schedules its own action against its monotonic clock and independently enforces lease expiry. It must restore suspended resources even if the coordinator disappears or the network is unavailable at the end of the window.
- Cancellation, refusal, late acknowledgement, missed start, lease expiry and actual completion are explicit outcomes and should be recorded as events.
- Required participants, optional participants and deliberately excluded nodes must be distinguishable. A coordinator or control path may need to remain active while other radios are quiet.

The local resource arbiter can be useful before any distributed protocol exists. It can prevent incompatible local activities from overlapping—for example, an ADC2 radio-off window, OTA transfer, flash compaction, or a sensor operation that monopolizes an SPI bus. Existing `suspendWifi()` is a narrow example of this kind of arbitration; it currently uses an OTA-state check rather than a general resource-lease service.

For distributed radio silence, commands must be exchanged and acknowledged before participants turn off their radios. Nodes should have a pre-agreed start and automatic resume deadline; relying on a message sent during the quiet interval to restore connectivity would be a deadlock. If required nodes do not acknowledge preparation, the coordinator should cancel rather than silently perform a partially coordinated measurement.

Clock quality is part of the operation contract. Each node should report its estimated offset/uncertainty, and the coordinator should add guard intervals or refuse the operation when the bound is too large. Ordinary NTP/Wi-Fi synchronization should not be assumed to provide microsecond-level simultaneity. Precision radar or phase-coherent sensing may require a dedicated wired trigger, shared oscillator, PPS source, or radio hardware designed for synchronization.

This is a future shared capability, not a prerequisite for the first telemetry release. The first step is to define capability descriptions, group/operation identities, local resource leases and failure semantics, and instrument the existing Wi-Fi suspend/resume operation. A distributed coordinator and transport adapters can follow when a concrete multi-node experiment exists.

### 6.7 Existing technology patterns worth borrowing

The goal is to reuse concepts, not automatically adopt a large middleware stack:

- **ESP-NOW** is a useful low-overhead peer transport for discovery, short commands, acknowledgements and small observations without an IP router. It is not a complete reliable group-coordination protocol: application acknowledgements, retries, sequence numbers and duplicate handling remain necessary. Payload limits depend on ESP-IDF/protocol version (v1 frames are 250 bytes; newer v2 support allows larger frames). See the [ESP-NOW programming guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/network/esp_now.html).
- **ESP-WIFI-MESH** provides self-organizing Wi-Fi topology, including root/parent selection and reconnection. It solves network formation/routing, not the meaning or safety of coordinated operations. Its self-organizing mode owns Wi-Fi API calls, so unrelated application Wi-Fi management must not conflict with it. See the [ESP-WIFI-MESH guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/api-reference/network/esp-wifi-mesh.html).
- **MQTT** is a practical brokered pub/sub option when a reliable gateway or broker is available. It is useful for asynchronous state and commands, but a broker dependency is not ideal for autonomous peer-to-peer operation.
- **DDS / micro-ROS** offers richer typed pub/sub and QoS concepts used in robotics. Micro XRCE-DDS puts a small client on the constrained node and an Agent between it and the DDS global data space. It is a useful reference if robotics-style orchestration becomes a real requirement, but likely excessive for the first ESP System implementation. See [Micro XRCE-DDS](https://micro.ros.org/docs/concepts/middleware/Micro_XRCE-DDS/).
- **Eclipse Zenoh** is conceptually close to the desired direction because it combines pub/sub, queries and data at rest across peer, brokered and hybrid topologies. It merits a later footprint/ESP32 feasibility study rather than being selected now. See [Zenoh overview](https://zenoh.io/docs/overview/what-is-zenoh/).

For a set of microphones, the fabric can schedule a common capture operation and align buffers by timestamps. Whether this is adequate depends on the intended result. Coarse event correlation or sound-level comparison tolerates much looser timing than phase-coherent beamforming. For coherent multi-microphone processing, wall-clock synchronization and a future start command alone are not enough: sample-clock drift and capture latency require calibration and potentially a shared clock, wired trigger/PPS, or another hardware synchronization path.

For spatial temperature measurements, the same fabric is much simpler: each node reports a calibrated observation with acquisition time, sensor identity and location metadata. A logical instrument can query these series and derive a spatial or combined measurement while retaining provenance and the individual source readings. In both cases, the logical instrument is a composition of capabilities, not a single firmware image.

## 7. OTA and deployment model

ESP-IDF's normal OTA mechanism switches between application slots: it writes the inactive slot, selects it for the next boot, then boots and optionally validates that application. The two OTA slots are rollback/update alternatives, not two concurrently executing application firmwares. A dual-core ESP32 runs one firmware image under FreeRTOS SMP; the cores do not host independent OTA applications.

Keep the OTA/boot foundation small and stable. ESP System should provide a compact core plus optional services that applications link in when needed. Updating an application that includes a service still updates the application image as a whole. Do not introduce a dynamic native-code plugin loader merely to avoid reflashing: it creates ABI compatibility, memory protection, signing, versioning and rollback problems disproportionate to the likely benefit.

For independently changing behaviours, prefer:
- separate physical nodes, each with its own application image and OTA lifecycle, cooperating through stable capability/operation contracts;
- a gateway or home server for rapidly changing orchestration, visualization and heavier processing;
- configuration or declarative policies for changes that do not require new executable code.

This allows multiple application firmwares to run simultaneously across a device group without requiring multiple application images to run on one ESP32.

## 8. Host testing and portable core

Aggregation, retention policy, schema validation, query planning and operation-state logic should be ordinary C++ code with no direct dependency on Arduino, ESP-IDF, FreeRTOS or hardware peripherals. This makes them testable on a development computer and in CI.

A small native test target can use synthetic observations and fake clock/storage interfaces to test:
- correct merge of statistics for unequal counts and irregular timestamps;
- min/max timestamps, mean, variance and data-quality counts through multiple compaction levels;
- boolean state duty time, transition counts, counters and reset/wrap handling;
- duplicate, out-of-order and missing observations;
- retention boundaries and per-series overrides;
- bounded range queries and downsampling that preserves extrema and events;
- versioned record decode, truncated writes, CRC failures and recovery to the last valid block;
- operation prepare/commit/cancel, lease expiry, participant refusal and coordinator loss.

GitHub Actions can run these tests automatically on each push/PR; local execution can be a single documented command. Host tests do not emulate flash wear, real power interruption, RF timing, ADC behaviour or ESP-IDF scheduling. Those remain target-hardware integration tests. A fake storage backend can test the storage engine's logic, followed by LittleFS/raw-flash tests on real hardware.

The goal is not to introduce a parallel development environment for the entire firmware. Only the portable algorithms and data contracts need to compile natively; Arduino adapters, Wi-Fi, filesystem drivers and hardware remain in the existing PlatformIO ESP32 build.

## 9. Recommended implementation stages

1. **Treat the merged Wi-Fi suspension and cold-storage integration as the current baseline.** Confirm any remaining device-specific radio-off, ADC2 and reconnection behaviour alongside development; this does not block the host-side telemetry API, aggregation or storage prototype.
2. **Agree the semantic model and query contract.** Specify the in-process append/query API, versioned HTTP query representation, clock-quality/monotonic timestamp semantics, and retention-profile configuration. Host-test aggregation/merge behavior. Do not choose exact flash bytes or resize partitions yet.
3. **Prototype the relational schema on the host.** Run the provisional SQLite schema, parameterized queries and representative retention operations against a normal host SQLite build. Measure row/index/page overhead and query behaviour with synthetic cold-storage and solar-lamp histories.
4. **Validate SQLite on hardware before choosing the production port.** Test a compatible component on the current Arduino/IDF toolchain and assess a separate newer-framework build. Start with the existing 8 MiB layout; measure firmware size, peak heap/stack, cache use, transaction latency, flash writes, LittleFS recovery and interrupted-transaction behaviour. Do not assume WAL works until the VFS locking/shared-memory path is verified.
5. **Integrate with cold storage.** Add acquisition timestamps for ADC1, use existing ADC2 acquisition timestamps, log only new observations when due, emit refrigeration/system events, and use range queries to power a zoomable chart.
6. **Abstract and reuse.** Move the proven store/query engine into ESP System; add generic system diagnostics and a generic management viewer. Keep cold-storage series and chart semantics in the application.
7. **Use the solar-lamp scenario as a second requirements profile, not a hardware dependency.** Its intended battery/sleep/intermittent-network behaviour should influence the shared abstractions now. A physical lamp prototype can later validate power lifecycle, wake diagnostics, store-forward batching, energy-aware OTA and multi-node coordination.

## 10. Explicit non-decisions

This RFC does not select:
- a fixed C++ ABI or final public class names;
- SQLite as a mandatory production dependency (it is the preferred database prototype, pending target validation);
- the final SQL schema, indexes, migrations and SQLite port/version;
- rollback-journal settings versus WAL, cache size and transaction batching;
- a final 4 MiB storage redesign; the current 128 KiB filesystem profile is not the first SQLite target;
- fixed retention horizons or compaction ratios;
- a universal graph layout;
- exact C++ method names and HTTP JSON field names (the API shape above is a proposal);
- distributed coordination protocol, consensus/quorum rules and transport;
- Wi-Fi versus Zigbee/Thread as a universal transport;
- a complete device-fabric protocol or general distributed-consensus algorithm;
- a full cloud/fleet management service.

These should be decided by a minimal prototype and measurements, not by guessing from one application's current data volume.

## 11. Acceptance criteria for the first telemetry release

- Applications can register series and write typed observations/events without knowing the storage backend.
- Acquisition timestamp, quality and optional uncertainty are represented without forcing those fields into every record.
- Duplicate/cached observations are distinguishable from new measurements.
- Aggregation statistics merge correctly across multiple compaction levels, including irregular sample counts.
- Boolean/state/counter series use appropriate summaries rather than numeric means.
- Range queries are bounded and return metadata about resolution and gaps.
- Interrupted writes/compaction recover without silently formatting history.
- Schema migrations are versioned and transactional; recovery/integrity failures are visible and preserve export/recovery options.
- Storage health and retained time range are observable.
- The selected database backend has measured RAM, firmware-size, flash-write and power-loss behaviour on each supported target profile.
- Cold-storage history can be visualized across at least 30 days within the measured partition budget.
- Application code remains responsible for physical sampling, refrigeration policy and lamp behavior.
