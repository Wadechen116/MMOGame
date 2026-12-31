# Town services V2: blessing goddess and pets

Status: codec/profile foundation for owner adoption. This does not enable any live service, UI, NPC or companion effect. `TownAdvancedWire.h` and `TownAdvancedProfile.h` are independent of the published/default profile and the existing DevelopmentTownV1 (protocol 1/build 5).

## Identity and routing

The new exact tuple is **release protocol 1, client build 6**, local profile `DevelopmentTownV2`. Default is Disabled. An accepted tuple, authenticated character, active world, service declaration, NPC range/context, ownership, catalog and request-id/receipt checks remain caller responsibilities. Header admission is syntax only.

New body prefix is byte `2`; integers are explicit little-endian and floating positions are finite IEEE binary32. Fixed structs are never `memcpy` wire representations. `Name` remains 33 canonical bytes: 1–32 printable ASCII bytes, NUL, then zero padding. Localized names remain presentation/catalog policy.

| Direction/opcode | Type | Body bytes |
| --- | --- | --- |
| C2S 85 | GoddessRestore | 21 |
| C2S 86 | PetBuy | 27 |
| C2S 87 | PetSummon | 25 |
| C2S 88 | PetDismiss | 25 |
| S2C 1108 | GoddessResult | 30 |
| S2C 1109 | PetRoster | 26 + 21 × count, count ≤64; max1370 |
| S2C 1110 | PetCatalog | 22 + sum(63 + 15 × effectCount), ≤64 rows and ≤16 effects/row; representation max19414 |
| S2C 1111 | NpcSpawnV2 | 64 |
| S2C 1112 | DialogOpenV2 | 29 |
| S2C 1113 | PetResult | 67 |

1114 remains reserved. No Capabilities80 is admitted. For protocol1/build6 only, existing town 81–84/1100–1107 retain their original **version1 bodies and masks**, and the legacy server header range1001–1048 remains available. Build6 does not inherit hit1049, EXP64 1050–1053, Dev3 probe1060, dungeon, guild/reward features or future opcodes. Legacy baseline body checks and phase checks must still be applied by the existing handlers.

`TownFeatureProfile` and `TownServicesWire` remain unchanged: Build5 does not admit any new opcode, bit or version2 body. Server and client must explicitly configure matching Build6 before this protocol is used. No `build >= N` inference is permitted.

## Service identities and NPC/dialog layouts

Goddess is64 and Pet is128, combined known services255. Existing bits1–32 retain their meanings. `ServicesFromNpcKind` maps kinds1–9 through V1, appended kind10 to Goddess, proposed appended kind11 to Pet, and unknown values to0. The owner must add/validate kind11 in its own registry; this helper does not modify the server enum.

The new NPC64B and dialog29B retain the old field order/offsets but use prefix2 and opcodes1111/1112. NPC: prefix@0, npcId u32@1, mapId u32@5, x f32@9, y f32@13, services u32@17, shopTableId u32@21, Name33@25, facing u16@58, radius f32@60. NPC/map ids1..65535; coordinates [0,65536) reject negative-zero/nonfinite; facing0..359; radius1..8. A nonzero shopTableId is required exactly when the ordinary Shop bit is present; Pet-only/Goddess-only NPCs use0. `NpcSpawnV2` may advertise mixed known services, and old basic NPCs may continue using1100 with V1 mask63.

Dialog: prefix, requestId u64, npcId u32, contextId u64, services u32, shopTableId u32. Request/context nonzero. Old interact81 may request such an NPC only in a Build6 realm; the server then returns1112. Context closure/despawn still uses the original V1 messages. A handler must not send an extended mask in a V1 message.

## Goddess

GoddessRestore: prefix, requestId u64, npcId u32, contextId u64. The requester cannot supply HP, MP, a status mask, price or cooldown.

GoddessResult: prefix, requestId u64, npcId u32, contextId u64, GoddessCode u8, clearedAilments u32, retryAfterMs u32. This is a correlated notification only: **it must not directly clear a UI status or overwrite HP/MP**. Apply vitals, balances and status state only from the appropriate authoritative state updates. In particular, an absent/zero field in a failed notification is not an instruction to reset the wallet or vitals.

GoddessCode wire identities0..11 correspond by name to current owner outcomes Ok, UnknownNpc, NotGoddess, WrongMap, OutOfRange, BadPosition, Dead, InCombat, OnCooldown, NothingToRestore, NotEnoughGold, BadState. Additional service refusals are Stale12, Conflict13, Unavailable14. Map by explicit names, not by casting an evolving server enum.

Known negative-ailment identities are bits0..7 (`0xff`, including Curse); unknown bits reject. This is representation, not cleansing permission. The current server policy cleans only0x7f and preserves Curse; positive buffs, cooldowns, combat locks, mount state and resurrection are not part of this notification. Failure requires clearedAilments0. Nonzero retryAfterMs is allowed only for Ok (remaining cooldown), OnCooldown or InCombat; the value is a server-supplied remaining duration, not a client clock timestamp or a fixed balance choice.

The server must deduplicate correlated requests before applying effects. A retry cannot heal twice, charge twice or reset the cooldown. The existing pure GoddessService performs policy checks but does not itself supply network authorization, a durable operation receipt or atomic persistence across character/wallet/state stores; owner integration must define those boundaries.

## Pet requests and catalog

PetBuy: prefix, requestId u64, npcId u32, contextId u64, catalogId u32, tenure u8, currency u8. Tenure is0/7/30 (permanent/7-day/30-day), currency0/1 (gold/points); all identifiers/context are nonzero. Actual price, currency eligibility and renewal policy come from the server catalog, never the request. The current catalog's price0 means **tenure unavailable**, not a free pet.

PetSummon and PetDismiss: prefix, requestId u64, expectedRosterRevision u64, instanceUid u64; all nonzero. These operations need no NPC context and can be requested outside town, but only the authenticated owner's roster may be changed. Server checks liveness, expiry, existing active UID and revision. A stale dismiss must not dismiss a newly summoned different pet.

PetCatalog header: prefix, npcId u32, contextId u64, revision u64, count u8. Each row: catalogId u32, Name33, currency u8, price7 u64, price30 u64, pricePermanent u64, effectCount u8, followed by effects `(kind u8,value u64,chanceBasisPoints u16,skillId u32)`.

Rows have unique nonzero catalog ids, a canonical name, valid currency, at least one offered nonzero tenure price, and prices0..INT64_MAX. Effects use the exact `CompanionEffects` Pet field shapes and units: applicable unique kinds, at most16 effects, uint32-bounded representation values and probability1..10000 as appropriate. Pet applicability currently permits six kinds; the larger representation cap does not permit duplicates or mount effects. Empty catalogs/cosmetic no-effect rows are valid. A syntactically nonzero skillId is **not** catalog membership, authorization, a client RNG decision or permission to cast a placeholder spell.

## Roster and results

PetRoster header: prefix, revision u64, serverEpochMs u64, activeUid u64, count u8. Each owned row: instanceUid u64, catalogId u32, tenure u8, expiresAtMs u64. Species is implicitly Pet. Revision/nonempty identifiers are nonzero; epoch values are0..INT64_MAX. Permanent requires expiry0; rental requires positive expiry. UID and catalog ids are unique within the snapshot, matching the one-holding-per-species renewal model. An invalid owner database with duplicate species must be refused, not silently normalized. The current owner loader does not establish all of these invariants itself; validate before encoding.

activeUid is0 or references exactly one owned row active at serverEpochMs; equality to the expiry instant is expired. Expired inactive rows may still be listed for display/renewal. Client monotonic/elapsed clocks must not be mixed with these epoch-millisecond values.

PetResult fields: prefix, requestId u64, operation u8, PetCode u8, npcId u32, contextId u64, catalogId u32, instanceUid u64, rosterRevision u64, walletRevision u64, gold u64, points u64. Operations Buy1, Summon2, Dismiss3. For Buy, NPC/context/catalog are nonzero; successful Buy has a real allocated/renewed UID, committed rosterRevision and walletRevision plus valid complete balance. Failed Buy has UID0 and all mutation/revision/balance fields0. For Summon/Dismiss, NPC/context/catalog are0; instanceUid is the requested UID (also on failure). Success has nonzero rosterRevision and canonical zero walletRevision/balance; failure has rosterRevision0 as well. No missing fields may be fabricated as an empty authoritative roster or zero wallet.

PetCode0..12 map by name to owner Ok, UnknownPet, NotAPet, TenureNotOffered, AlreadyPermanent, BadClock, NotOwned, Expired, Dead, AlreadySummoned, NotSummoned, TooMany, BadUid. Additional transport/service outcomes: Forbidden13, Conflict14, Stale15, InsufficientGold16, InsufficientPoints17, UnknownNpc18, OutOfRange19, Unavailable20. Server code should use an explicit adapter and reject unhandled local values.

A successful result references the committed full1109 roster revision; send the authoritative snapshot and correlate that revision before declaring acquisition/summon/dismiss complete. Buffer a bounded matched pending result if the snapshot arrives later. Refusals never mutate roster/wallet. Result correlation includes the request operation and NPC/context/catalog or requested UID. Apply monotonically increasing revisions, retire pending contexts on map/disconnect/death, and use persistent receipt-compatible, session-independent request IDs. The codec itself owns none of that state.

The owner's current DbWalletStore keeps legacy character gold as the only gold authority, while the generic pet purchase op helper targets TownItemStore wallet deltas. Wire fields do not resolve that storage difference: owner must choose a consistent gold charge policy/transaction boundary before enabling gold pet purchases. Points/wallet/roster/receipt commit and replay handling must not be faked by client-side deduction or by copying catalog ids into UIDs.

## Implementation and verification

Public `Valid` overloads validate descriptors; fixed types expose typed `Body<N>` aliases plus `Encode(value,body)` / `Decode(data,size,out)`. PetRoster/PetCatalog encode into bounded byte vectors. Failed encode/decode leaves output untouched. V1's pinned explicit-LE Reader/Writer byte primitives are reused; there is no raw object copy. Decode validates counts before resizing, rejects unknown values/noncanonical names/trailing data, and never trusts merely a header-size admission.

Evidence resides under `build-reports/rc8-town-20261231/services-wire`: exact source closure, old-V1 input hashes, owner reference pins, GCC strict and ASan/UBSan logs, golden bytes, unaligned/truncated/duplicate/invalid-enum tests, full65536-opcode size matrices, output-preservation checks, and cleanup accounting written before deleting owned caches. These are codec/profile tests; there is no live Goddess/Pet server acceptance or new UI claim in this lane.
