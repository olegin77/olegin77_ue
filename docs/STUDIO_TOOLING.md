# Studio tooling — recommended GitHub stack (research 2026-06-20)

Top-starred, permissive (MIT/BSD/Apache) repos to strengthen the LittleWerse/WAIRLD studio
(UE 5.8 C++ dedicated-server MMO, 20k-in-one-location). Researched via web; nothing installed yet.

## 🔴 Directly relevant to the current MapForOleg crisis (install/use FIRST)
- **Fixup-Redirector-Unreal** (revoconner, MIT) — https://github.com/revoconner/Fixup-Redirector-Unreal —
  batch-fixes redirectors WITHOUT the editor choking on 500MB+ monoliths. Use for the broken-ref / moved-path
  cleanup on MapForOleg before World Partition. (Engine "Fix Up Redirectors" chokes on this map.)
- **ProjectCleaner** (ashe23, MIT, ~210★) — https://github.com/ashe23/ProjectCleaner — finds/removes unused
  assets + empty folders with reference scanning. Use for the 66GB pack audit + de-bloat before WP convert.
  Caveat: targets ≤5.4 asset-registry API → budget a small 5.8 recompile/port.

## Netcode / ECS (Cat 1)
- **flecs** (SanderMertens, MIT, ~8.4k★) — archetype ECS for millions of entities + live Explorer (remote
  runtime inspector). Evaluate vs/with our EnTT core; Explorer is an ops win for inspecting the cellapp sim.
- **EnTT** (skypjack, MIT, ~12.8k★) — the ECS we use; track upstream, pin a release. `entt::meta` useful for snapshot reflection.
- **mas-bandwidth/netcode (+reliable,+serialize,+yojimbo)** (BSD-3) — Gaffer secure-UDP connect-token auth +
  reliable + bit-packer. HIGHEST-VALUE reference/oracle for our hand-rolled layers; ADOPT the connect-token
  auth model for secure handshake (alongside GNS). https://github.com/mas-bandwidth/netcode
- **GameNetworkingResources** (gafferongames, MIT, ~7k★) — canon netcode papers; spec for WairldNet interpolation/lag-comp parity.
- **skywind3000/kcp** (MIT, ~16.6k★) — fast ARQ reliable-UDP; now a fallback/benchmark vs GNS (we took GNS).

## Orchestration / DevOps (Cat 2) — the "наладить оркестрацию" answer
- **Agones** (Apache-2.0, ~6.5k★) — K8s GameServer/Fleet/Autoscaler. TOP pick: wrap each cellapp SHARD (already
  a separate process) as an Agones GameServer; FleetAutoscaler scales shards for one 20k location. ⚠️ Linux server tier.
- **Quilkin** (Apache-2.0) — UDP edge proxy/mesh (routing, token access-control, DoS filter, telemetry). Pairs
  with Agones (xDS+TokenRouter); clients hit one stable endpoint while shards scale. ⚠️ Linux.
- **Nakama** (Apache-2.0, ~9k★) — metagame backend (auth, friends, chat, matchmaking, persistence). Owns
  identity/social; hands authenticated session to our UDP sim. Complements, not replaces, our realtime server.
- **Pterodactyl** (MIT, ~38k★) — container server panel for dev/staging fleets (lighter than K8s). ⚠️ avoid the
  Pelican fork = AGPLv3.

## UE MCP (Cat 4) — complementary to the native Epic `unreal` MCP
- **believer-oss/claireon** (MIT, ~100★) — in-editor HTTP MCP with deep asset read/search/edit, per-worktree
  port, Win64-tested on 5.x + Claude Code. Best-fit SECOND MCP for asset-level automation. Keep Epic native as primary.
- **chongdashu/unreal-mcp** (MIT, ~2k★) — Blueprint/actor automation; EXPERIMENTAL (pin a commit, keep out of CI).
- **remiphilippe/mcp-unreal** (Go, single binary) — headless build/test MCP; good for CI. Verify license.

## Load-testing (Cat 5)
- **Locust** (MIT, ~26k★) — distributed load gen; write a UDP-protocol "user" = one fake player, push toward
  20k vs a shard with live latency charts. BEST harness. + **yojimbo** (BSD-3) for packet-timing-exact C++ bot swarms.

## Recommended order + how it connects
1. Asset hygiene (low risk): ProjectCleaner + Fixup-Redirector on MapForOleg before WP convert.
2. Second MCP: register Claireon alongside `unreal` for asset automation.
3. Netcode: netcode/reliable/serialize as oracle; adopt connect-token auth.
4. Load-test: Locust (distributed) + UDP adapter → baseline shard player counts.
5. Orchestration: make C++ server Linux-buildable → each shard = Agones GameServer; Quilkin UDP edge; Nakama
   metagame; (Pterodactyl for dev). Runtime: Player→Nakama(login/match)→Quilkin edge→Agones-allocated cellapp
   shard (EnTT/Flecs+AOI+GNS/bit-deltas)→WairldNet client renders via MassCrowd. Locust/yojimbo bots exercise
   the path; FleetAutoscaler scales; Unreal Insights + Quilkin metrics + Flecs Explorer = observability.

⚠️ Caveats: Agones/Quilkin need LINUX server tier (UE client stays Windows → make the 20k C++ server
cross-platform). Pelican=AGPLv3 avoid. TrinityCore=GPLv2 reference-only. ProjectCleaner needs 5.8 port.
