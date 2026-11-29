# Left 4 Insurgency 2 (L4I2) plan

Goal: play the stock L4D2 campaigns as Insurgency 2 (INS2) Security soldiers. Every survivor, human or bot, is an INS2 soldier: INS2 movement, player controller, weapons with attachments, viewmodel and hands, third-person model and animstate, and the local HUD. Survivor bots move, aim and handle weapons like stock INS2 bots; only their decisions (L4D2 AI behavior) stay L4D2. L4D2 keeps common infected, special infected, the Director, map progression, item population and finales.

Nothing from the earlier `left4insurgency2` attempt is reused: no code, decisions or generated build files.

Evidence notation: `S:0x…` = INS2 `server.dll`, `C:0x…` = INS2 `client.dll` (both `F:/Steam/steamapps/common/insurgency2/insurgency/bin/x64`, IDA databases under `~/.omp/agent/idbs`), `vpk:path` = file inside the INS2 VPKs, `path:line` = this repo. Every value below was read from those sources on 2026-11-27. Items marked **[M0]** are not resolved yet and are M0 work.

Reference engine source. These trees are **read-only lookup aids, not evidence** (rule 1): never edit them and never copy code from them.

| Tree | Use it for | Pointers |
|---|---|---|
| TF2 engine, `E:\SourceEngine` (git `bd9a4e0`) | The closest match to **our** engine (SDK2013 x64 / TF2 branch): engine-side behavior, interfaces and limits that INS2 features must map onto | `engine/`, `game/shared/gamemovement.cpp`; `datamodel/dmserializerbinary.cpp:47` (binary DMX current version 2) |
| CS:GO engine, `F:\cstrike15_src` | The closest match to **INS2's** CS:GO-branch base code: base-class layouts and vtable order for M0 slot alignment, and how base code reads a value before porting the INS2 override | `game/shared/gamemovement.cpp`, `game/shared/multiplayer/multiplayer_animstate.cpp`; operator stacks `engine/audio/private/snd_op_sys/sos_system.cpp`, `soundemittersystem/soundemittersystembase.cpp:784,914-918` (`soundentry_version`, `operator_stacks`); binary DMX up to `DM_BINARY_VER_STRINGTABLE_LARGESYMBOLS` `datamodel/dmserializerbinary.cpp:56,424-623` (the PCF encoding 5 reader in M5) |

## 0. Rules for agents working from this plan

Read this section before touching code. A rule break here is a failed task, even if the build passes.

1. **Do not guess code. This is the most important rule.** A guessed function compiles, runs and looks plausible, but it ships wrong behavior that nobody can trace later, and every later step builds on it. The earlier attempt failed this way: slow movement, no sprint, no aiming.
   - Every ported function body comes from the INS2 disassembly or decompilation at a cited address. Every constant comes from the binary, a theater file or a stock capture.
   - Public SDK2013 or CS:GO source (including the reference trees above), other games, memory of "how Source usually does it", and "reasonable" defaults are **not** evidence. They may be used to name or structure code only after the binary confirms the match: same slot, same strings and constants, same control flow. INS2 changed the CS:GO base in places. Where `F:\cstrike15_src` and the INS2 binary disagree, the binary wins.
   - If the evidence cannot be found, do not write a placeholder, an approximation or a stub. Record the item as **unresolved** in `L4I2_LEDGER.md`, stop that item, and report it.
2. **Every value in this plan is a snapshot.** Re-read the cited address, file or line before porting from it. If the source disagrees with the plan, the source wins: fix the plan in the same change.
3. **Do not tune by feel.** If ported behavior does not match a stock capture, find the cause in the disassembly. Never adjust numbers until the result looks right.
4. **No unlisted additions.** Non-stock behavior is allowed only where §1 lists and labels it (ammo-pile health, M67/M18 lures, melee shove, random attachments, no scope zoom). Anything else that is not stock INS2 or stock L4D2 needs the user's approval first.
5. **Keep L4D2 isolated.** Changes outside `ins2/` go inside `#if defined( INSURGENCY2 )` (the one exception is in §1), and the §6 preprocessor gate must pass. Do not change `/l4d2` behavior.
6. **Nothing from the earlier `left4insurgency2` attempt** may be copied, consulted as a reference or built on.
7. **IDA databases are shared.** Rename, comment or retype only after the identification has a ledger row. After read-only work, close with `save=False`.
8. **No loose evidence files.** Findings go into `L4I2_LEDGER.md` or this plan. Do not leave dumps, logs, screenshots or scratch scripts on disk after their content is recorded. The only evidence code kept in the repo is the M0 scripts.
9. **Report only what was observed.** Say which check was run and what it showed. Anything not run is stated as not verified. Inferences are labeled as such.
10. **Runtime tests:** if the game seems stuck, take a screenshot first, because engine error popups block silently. Watch for the client process exiting. Never stage large binaries in git, even with LFS.

## 1. Decisions

| Topic | Decision | Evidence |
|---|---|---|
| Build identity | New VPC game `L4I2` (`/l4i2`). It compiles all L4D2 code plus INS2 code with `L4D2;INSURGENCY2`. `/l4d2` stays the original L4D2 build. | `$Games` list `src/vpc_scripts/default.vgc:11-24`; game projects keyed by `[$L4D2]` in `projects.vgc:69,113,121` |
| Game folder | `game/left4insurgency2`, launcher `left4insurgency2_win64.exe`. There is no `mod_` prefix: nothing needs to tell this mod apart from a retail game folder. The launcher derives the game folder from `-game` or its own file name (M1), so the exe name and the folder name must agree. | `GAMENAME` sets the output folder (`client_l4d2.vpc:8`, `server_l4d2.vpc:8`); `OUTBINNAME` sets the exe name (`launcher_main_mod_l4d2.vpc:1`, `launcher_main.vpc:12`) |
| Source folders | `src/game/{shared,client,server}/ins2/`, laid out like `l4d2/` (`player/`, `weapons/`, `theater/`, `bots/`, `hud/`, …). | — |
| Shared-code edits | Every change outside `ins2/` goes inside `#if defined( INSURGENCY2 )` … `#endif`. The `/l4d2` preprocessor output of each touched file must equal `master` (gate in §6). The one exception is the launcher's server.dll path decoding (M1). It is not game code, and `mod_l4d2_win64.exe` still resolves to `mod_l4d2`. | — |
| Fidelity | INS2 behavior comes from the INS2 DLL disassembly plus stock-game measurements. Every ported function gets a ledger row (address → source symbol). Code without evidence does not ship. | RTTI intact, PDB absent (§2.1) |
| Who is INS-controlled | Every living, unpinned survivor-team player, **human or bot**. Infected and pinned survivors run L4D2 code. | User decision |
| Survivor bots | `SurvivorBot` becomes `NextBotPlayer< CINSPlayer >`. It gets INS2 model, animstate, movement, weapons and attachments. Body (aim tracking and turn rate) and locomotion (sprint, walk and prone holds, path speeds) are ported from `CINSBotBody`/`CINSBotLocomotion`. The L4D2 `SurvivorIntention`/behavior tree stays and decides what to do; its weapon queries are adapted to INS2 weapons. INS2 bot behaviors (`CINSBotAttack*`, `CINSBotMainAction`, …) are not ported. | §2.4 |
| Health | Stock INS2: theater hitgroup damage, death at 0 HP, no incap and no ledge hang. Dead survivors come back through L4D2 rescue closets or on the next map. | `DamageHitgroups` §2.5 |
| Gear and model | No player templates. Each survivor slot gets a fixed coop gear set; the armor's `player_model_override`/`viewmodel_hands_override` choose the model and hands, and the gear weight feeds speed and stamina (proposed table in §4 M3). | `vpk:scripts/theaters/default_gear_test.theater` |
| Theater | `mp_theater_override` if set, else `default_checkpoint`. That is the file stock INS2 loads for coop checkpoint: theater `default` plus the `<theater>_<mp_gamemode>` override. L4D2's `mp_gamemode` is `coop`, so the name is set explicitly. | Loader `S:0x180384200`, selection `S:0x1802a8c60` (§2.5) |
| Consumables | Medkit, pills, adrenaline and defib spawns are removed. Ammo piles do an INS2 magazine refill and also restore health (an addition, not stock). INS2 resupply cooldown convars are not used; L4D2 ammo piles have no cooldown. | `CWeaponAmmoSpawn::Use` `src/game/server/l4d2/weapons/weapon_spawn.cpp:823` |
| Throwables | Molotov → `weapon_molotov`, pipe bomb → `weapon_m67`, bile jar → `weapon_m18`. The M67 projectile joins the pipe-bomb lure list during its fuse. M18 detonation applies the bile splash. Both lures are additions. | §2.10 |
| Melee | `weapon_kabar`, `weapon_gurkha`. Hits also shove infected through the L4D2 shove path (an addition). There is no other shove. `+toggle_zoom` (MOUSE2) is ironsight, as in stock binds. | `vpk:cfg/config_default.cfg` |
| Weapon attachments | Every weapon that spawns rolls a random, theater-valid upgrade set: for each upgrade slot, pick none or one allowed upgrade. This covers map spawns, Director spawns and bot loadouts. Attachments persist across map transitions. Randomization is an addition; validity rules are stock (§2.6). | User decision |
| Scopes | No in-scope zoom: there is no picture-in-picture render (`_rt_Scope`, `CScopeSkyBoxView`). An optic behaves like an ironsight, using the upgrade's `optics_fov_override` ironsight FOVs. `fov_wpn_scope` is ignored. | User decision; PiP path §2.8 |
| HUD | INS2 HUD for local weapon state (clip count, firemode, weapon selection, damage indicator). L4D2 keeps teammate panels, Director/finale/scripted HUD, instructor hints, chat, vote and SI HUD. | §2.8, §2.10 |
| Sounds | An offline tool flattens the INS2 `soundentry_version 2` operator stacks into v1 entries. Client code reproduces the near/distant crossfade and the speed-of-sound delay. | §2.9 |
| Special infected | SI code is unchanged. Survivors are still `CTerrorPlayer`, so pins, damage and Director logic keep running. A pinned survivor runs L4D2 movement. INS2 models have no pinned animations; that is deferred (user: ignore SI interaction for now). | — |

## 2. Evidence

### 2.1 Lineage and RTTI

- INS2 is built from the CS:GO branch: `S:0x18071c748` = `C:\Build\Staging\insurgency-staging\main\csgo\rel_pc\src\game\server\Release_insurgency\x64\server.pdb`. No PDB ships.
- This tree runs L4D2 game code on the **SDK2013 x64 engine** (`game/mod_l4d2/gameinfo_template.txt` mounts Source SDK Base 2013 MP). INS2 engine features (split-screen, operator stacks, CSM) map onto SDK2013 equivalents; game logic is ported exactly.
- The IDA databases are clean: no renames from earlier sessions.

| Class | Bases (RTTI) | vtable | Slots | vs. base |
|---|---|---|---|---|
| `CINSPlayer` | `CBaseMultiplayerPlayer` → `CBasePlayer` | `S:0x1806b5478` | 555 | 95 overrides + 35 new vs `CBaseMultiplayerPlayer` (520); 96 + 49 vs `CBasePlayer` (506) |
| `CINSNextBot` | `NextBotPlayer<CINSPlayer>`, `INextBotPlayerInput` | `S:0x18069ee20` | 573 | 20 overrides + 18 new |
| `CINSBotLocomotion` | `PlayerLocomotion` | `S:0x1806a4fa0` | 109 | 16 + 1 |
| `CINSBotBody` | `PlayerBody` | `S:0x1806a1550` | 91 | 18 + 3 |
| `CINSGameMovement` | `CGameMovement` | `S:0x1806b4ff0` | 79 | 33 overrides, 0 new |
| `CINSPlayerShared` | — | `S:0x1806b8e68` | 3 | — |
| `CINSPlayerAnimState` | `CMultiPlayerAnimState` | `S:0x1806bc538` / `C:0x1806f5f38` | 30 | 14 overrides |
| `CINSWeapon` | `CBaseCombatWeapon` | `S:0x1806c8280` | 472 | 45 + 100 vs `CBaseCombatWeapon` (372) |
| `CINSWeaponBallistic` | `CINSWeapon` | `S:0x1806c71c0` | 475 | 32 + 3 |
| `CINSWeaponMeleeBase` | `CINSWeapon` | `S:0x1806c9900` | 472 | 9 + 0 |
| `CINSWeaponRocketBase` | `CINSWeapon` | `S:0x1806ca8e0` | 474 | 15 + 2 |
| `CINSGrenadeBase` | `CINSWeapon` | `S:0x1806c5210` | 478 | 21 + 6 |
| `CINSViewModel` | `CBaseViewModel` | `S:0x1806cd318` | 244 | 4 |
| `C_INSPlayer` | **`C_BasePlayer` directly** (no multiplayer layer on the client) | `C:0x1806ebaf0` | 377 | vs `C_BasePlayer` 361 |
| `C_INSWeapon` / `C_INSWeaponBallistic` | `C_BaseCombatWeapon` | `C:0x18073bd28` / `C:0x18073aa08` | 492 / 495 | — |
| `C_INSViewModel` | `C_BaseViewModel` | `C:0x1807429f8` | 248 | — |
| `CINSInput` | `CInput` | `C:0x1806a0120` | 66 | — |
| `CINSPrediction` | `CPrediction` | `C:0x1806f5cf0` | 27 | — |
| `CINSViewRender` | `CViewRender` | `C:0x1806f7c20` | 43 | — |
| `ClientModeINSNormal` | `ClientModeShared` | `C:0x180706bc8` | 55 | — |
| `CHudWeaponInfo_ClipCount`, `CHudWeaponInfo_FireMode`, `CHudWeaponSelection`, `CHudDamageIndicator` | `CHudElement` | `C:0x18071f908`, `C:0x1807203c8`, `C:0x180720cf8`, `C:0x18070cc10` | 21 each | — |

### 2.2 Movement

`CINSGameMovement` overrides (slot: address, size, evidence). Slot names are assigned in M0 by aligning against the CS:GO-branch `CGameMovement` (`S:0x1805e8800`).

| Slot | Address | Bytes | Evidence |
|---|---|---|---|
| 1 | `0x1803353f0` | 451 | VProf `PlayerMovementTraces`, `start/end %f` |
| 11, 12, 15 | `0x180336860`, `0x180336070`, `0x1803366b0` | 1436, 621, 419 | — |
| 17 | `0x180334f00` | 1130 | VProf `CGameMovement::PlayerMove` |
| 28 | `0x180337c30` | 1941 | `Weight %i \| Speed %f \| Acceleration %f \| Friction %f` (speed/accel/friction from weight) |
| 38 | `0x180331330` | 614 | — |
| 42 | `0x180333e40` | 3552 | largest body |
| 43 | `0x180334c90` | 624 | RTTI `CFuncSimpleLadder`, `sprites/laserbeam.vmt` (ladder) |
| 48 | `0x1803337d0` | 1113 | — |
| 52 | `0x1803322c0` | 2141 | `CheckStuck`, `Killed stuck player` |
| 53, 56 | `0x180332b20`, `0x1803315a0` | 600, 2276 | — |
| 74 | `0x180335aa0` | 725 | RTTI `CFuncElevator` |
| others | 0, 6-8, 13-14, 16, 25-26, 30, 44-46, 49-50, 59-60, 65, 76 | ≤ 62 | accessors and stubs |

INS2 handles `func_simpleladder` and `func_elevator` itself; both lineages share the L4D engine branch. Its ladder convars are `ladder_climb_speed 120`, `ladder_mountdot 0.5`, `ladder_autocenter 1`, `sv_ladder_dampen 0.2`, `sv_ladder_angle -0.707`.

Movement values are theater data, not convars. They are parsed by `S:0x18038ad60` from `player_settings` (`vpk:scripts/theaters/base_player.theater`):

| Group | Values |
|---|---|
| speed | walk 80, run 170, sprint 288, crouch walk 46, crouch run 108, prone 54; side ×0.60, back ×0.65, side-step ×0.6, water ×0.72 |
| weight (60…640) | acceleration 4.20…4.10, deceleration 300…450, friction 4.20…5.00; `frac_jump_force 1.0` |
| stamina | max 120 (weight 60) … 40 (weight 640); regain 2.5; sprint take 2.5; jump take 15; damage take 0.25; landing viewpunch block |
| focus | time 2.0…5.0 s, cooldown 2.5…1.5 s, effectiveness 0.3/0.5/1.0 by stamina |
| slide | `min_sprint_time 1.2`, `post_sprint_grace 0.08`, distance 0.6…0.5, speed 240…180 by weight |
| lean | left offsets 14/11/8, right 27/25/8 (stand/crouch/prone), moving 8/5/4 and 12/8/6, roll 10, down 11 and 2 (crouch); lean speed 3.8; viewmodel lean speed 7…2 |
| turning | sprint ×0.85, lean ×0.95, crawl ×0.5; prone yaw limit 80, approach 20 |
| suppression | resistance 0.15, recovery 25 |

The parser also reads `frac_speed_reload`, `frac_speed_sights`, `reload_speed_frac`, `stamina_regain_crouched` and `stamina_regain_prone`, which the theater does not set. Their code defaults are **[M0]**.

Movement convars (server): `sv_stopspeed_prone 45`, `sv_backspeed 0.6`, `player_slide_{cooldown 3, duration 0.4, speedfrac_max 1.5, speedfrac_warmup 1, warmup_interval 0.15, speed_acceleration 10, probe_distance 16, probe_dot 0.4, sample_period 0.1, impact_epsilon 8}`, `player_prone_pushaway_{distance 42, speed 35, speed_ads 14, zmin 12, sufacezmax 0.5}`, `sv_debug_stamina 0`, `mp_fall_speed_safe 560`, `mp_fall_speed_fatal 720`, `mp_fall_speed_safe_iron 250`, `mp_fall_damage_threshold 0`, `mp_falldamage 0`, `sv_thirdperson_leandist 35`.

### 2.3 Player

Key `CINSPlayer` overrides, identified by their strings and convars:

| Slot | Address | Role |
|---|---|---|
| 22 | `0x180349a70` | Spawn: `SpawnProtection`, limb bodygroups |
| 65 | `0x18034be60` | TraceAttack: `hitbox %s \| dmg %f`, `sv_showdamage` |
| 67 | `0x180343b80` | OnTakeDamage: `mp_friendlyfire_damage 0.25`, `bot_damage`, `sv_takedamagedebug` |
| 70 | `0x18033f470` | Event_Killed: `damage:%d,hitgroup:%d,bullet:%d,fall:%d` |
| 292 | `0x180344630` | `player_hurt` event fields |
| 363 / 538 | `0x18033e3c0` / `0x180344c20` | Pain and hit sounds (`Player.DamageBullet`, `Player.Headshot_Helmet`) |
| 396 / 547 | `0x18035d8f0` / `0x180358c90` | Footsteps (`sv_footstep_sprint_time_sound 340`) |
| 437 | `0x18033cbb0` | Weapon give/equip: `Failed to pickup, slot is full` |
| 448 | `0x18035e430` | PlayerUse: `player_use_radius 96`, `player_use_tolerance 0.82` |
| 460 | `0x180345050` | PlayerRunCommand: usercmd sync, `sv_max_usercmd_future_ticks` |
| 523 | `0x1803516b0` | View punch: `view_recoil_tracking 0.45` |
| 529 | `0x180342f70` | Client settings: `cl_bipod_auto`, `cl_grenade_auto_switch`, `fov_desired` |
| 531 | `0x180343970` | Template apply: `Giving player %s template %s` (not ported) |

Networked state (string lists from the SendTable constructors):

- `DT_INSPlayerShared` (`S:0x180339fa0`): `m_iPlayerFlags`, `m_nPlayerSpecialRole`, `m_iLeanType`, `m_iDesiredLeanType`, `m_flLean`, `m_StanceTransitionTimer`, `m_iCurrentStance`, `m_iLastStance`, `m_iDesiredStance`, `m_flPivotYaw`, `m_FocusTimer`, `m_IronsightTransitionTimer`, `m_flViewOffsetBipod`, `m_vecBipodPosition`, `m_BipodTransitionTimer`.
- `DT_INSPlayer` (`S:0x180339600`) adds `m_Shared`, `m_flSprintTime`, `m_flFinishSprintTime`, `m_bWasSliding`, `m_flSlideTime`, `m_PlayerInventory`, `m_iCarryWeight`, `m_hGearEntites`, `m_iMyGear`, `m_hCarryItem` and `m_hElevator`. It also sends the L4D-lineage `m_flProgressBarDuration/StartTime`, `m_useActionOwner/Target` and `m_iCurrentUseAction`.
- `DT_INSLocalPlayerExclusive` (`S:0x180338d50`): `m_flStamina`, `m_flStartStamina`, `m_flVelocityModifier`, `m_bPlayerSuppressed`, `m_flLastRecoilTime`, `m_iRecoilShots`, ….
- `DT_INSSharedLocalPlayerExclusive` (`S:0x18033a3c0`): `m_bJumping`, `m_flNextStanceThreshold`, `m_bCrouchToggled`.
- `DT_PlayerInventory` (`S:0x18037b160`): template handles only.

The progress bar, use-action, eye angle, ragdoll, addon-bit and flash fields already exist on `CCSPlayer`/`CTerrorPlayer` (`src/game/server/l4d2/player/cs_player.h`, `terrorplayer.h`); `CINSPlayer` reuses them. `m_flStamina` and `m_flVelocityModifier` also exist on `CCSPlayer`, but with CS meaning (`CCSGameMovement` jump stamina). INS2 keeps its own copies in the INS tables, because a survivor switches between the two movement controllers when pinned.

### 2.4 Bots

- **INS2:** `CINSNextBot : NextBotPlayer<CINSPlayer>`. Bots drive the same `CINSGameMovement` through usercmd buttons (`INextBotPlayerInput`). New slots 558-571 (`S:0x1802f37b0`…`0x1802f4540`) are seven press/release pairs; they are the INS2 button inputs (sprint, prone, lean, …; names **[M0]**). Slot 110 (`0x1802f3210`) applies `nb_player_crouch/walk/move`.
- **Locomotion:** `CINSBotLocomotion::Approach` (slot 49, `S:0x1802fcfb0`) uses `ins_bot_path_update_interval 0.05`. Hold timings: `bot_loco_hurry_sprinthold_{min 0.25, max 1.0}`, `bot_loco_slowdown_walkhold_{0.25, 1.0}`, `bot_loco_pronehold_{3.0, 8.0}`, `bot_loco_path_minlookahead 120`.
- **Body:** `CINSBotBody` slots 58 and 60 (`S:0x1802f8380`, `0x1802f8710`): `bot_aim_aimtracking_base 0.45`, `bot_aim_angularvelocity_base 920` (`_ooc 800`), per-difficulty fractions. The weapon applies `bot_recoil_multiplier 0.8`.
- **L4D2:** `SurvivorBot : NextBotPlayer< CTerrorPlayer >` (`src/game/server/l4d2/player/bots/survivor_bot.h:19`), created by `NextBotCreatePlayerBot< SurvivorBot >` (`survivor_bot_admission.cpp:65`). `SurvivorLocomotion` hard-codes run 230 and walk 100 (`survivor_locomotion.cpp:154-162`); those become the INS2 speeds. Six bot files touch `CTerrorWeapon`/`GetWeaponID`: `survivor_bot_policy.cpp`, `survivor_coordinator_actions.cpp`, `survivor_dispatch_enemy.cpp`, `survivor_interaction.cpp`, `survivor_interaction_selection.cpp`, `survivor_speech.cpp`.

### 2.5 Theater

- **Loader** `S:0x180384200`. It loads `scripts/theaters/<name>.theater`; if `scripts/theaters/<name>_<mp_gamemode>.theater` exists, it loads that file instead. It then initializes these sections in order: `core`, `player_settings`, `teams`, `ammo`, `explosives`, `player_gear`, `weapons`, `weapon_upgrades`, `player_templates`. A failure in any section disconnects.
- **Selection** `S:0x1802a8c60`: a per-gamemode theater name, else `default`; a non-empty `mp_theater_override` (`S:0x180944c70`, default `""`) wins. `ins_server_loadtheater` / `ins_reloadtheater` reload it (`S:0x180385230`).
- **Coop chain:** `default_checkpoint.theater` → `default_coop_shared.theater` → `base_player`, `base_common_ammo_test`, `default_gear_test`, `default_weapon`, `default_weapon_upgrades`, `default_base`. Coop overrides change `team_access`/`weapon_cost` on 17 weapons and 2 upgrades. The `core` precache loads `scripts/ins_sounds_weapons.txt` and the other `ins_sounds_*` scripts.
- **Sizes:** 49 theater files; `default_weapon.theater` has 46 weapons and 15 explosives; `default_weapon_upgrades.theater` has 101 upgrades; `base_common_ammo.theater` has 118 ammo definitions; the gear files have 9 entries each.
- **Damage** (`player_settings.damage`):
  - `DamageHitgroups`: head 3, chest 3, stomach 2.5, left arm 1.6, right arm 1.65, left leg 0.7, right leg 0.75.
  - `VelocityHitgroups`: legs 0.2, chest/stomach 0.6.
  - `default_penetration_power 10`, `max_penetration_distance 300`; `BulletPenetrationPower` per `CHAR_TEX_*`.
  - Coop armor (`default_gear_test`) sets chest/stomach multipliers of 1.0 and `explosive_damage_frac` 0.75 (light) or 0.5 (heavy).

### 2.6 Weapons

- **Class mapping.** Theater weapons are not separate C++ classes. The `weapon_class` string maps through the table at `S:0x1806cd0a0` (`melee 1`, `grenade_frag 2`, `grenade_incendiary 3`, `grenade_smoke 4`, `grenade_flash 5`, `other_explosive 6`, `launcher 7`, `pistol 8`, `smg 9`, `rifle_automatic_fire 10`, `rifle_controlled_fire 11`, `lmg 12`, `shotgun 13`, `sniper_rifle 14`). It feeds the base-type table (`ballistic`, `melee`, `projectile`, `grenade`; `S:0x1806ccfe0`, users `S:0x1803b274a`). Explosive `entity_class` values map through `S:0x1806cc140`: `grenade_frag`, `grenade_flash`, `grenade_smoke`, `grenade_aoe`, `rocket`, `remote`. The `dumptheaterentityfactories` command (`S:0x18098bc80`) lists the registered factories.
- **Weapon definition parser.** Client `C:0x180317ae0`; the server equivalent is **[M0]**. Keys it reads: `sounds` (18 slots, `thirdperson_prefix`); `attachments` (muzzleflash, shellejection, laserpointer, addon); `particles` (`particle_muzzleflash_1st/3rd`, `particle_ejectshell`, `particle_tracer`, `particle_muzzle_smoke`, `brass_enable`, `links_*`); `fov` (`fov_plr_ironsight`, `fov_plr_focus`, `fov_wpn_scope`, `fov_wpn_default`, `fov_wpn_ironsight`, `fov_wpn_focus`); `act_table`, `reload_act_suffix`; `ammo_clip` (`ammo_type`, `clip_max_rounds` capped at 256, `clip_default`, `magsize_override`, `lose_rounds_reload`); `player_restrictions` (`allow_sprint`, `allow_lean`, `allow_jump`, `allow_sway`, `allow_jump_shoot`, `allow_sprint_shoot`, …).
- **Upgrade keys:** `allowed_weapons`, `upgrade_slot`, `attach_weapon`, `lock_slot`, `ammo_type_override`, `magsize_override`, `maxcarry_override`, `optics`, `optics_fov_override`, `viewmodel_attachments`, `world_attachments`, `weapon_abilities`, `weight`, `team_access`, `class_restricted`, `IsBase`, `import`.
- **Upgrade slots** (resolved through `import`): ammo 58, underbarrel 13, siderail 9, optics 9, barrel 7, magazine 5.
  - Example, `weapon_m4a1`: optics {2xaimpoint, aimpoint, elcan, eotech, kobra}, barrel {heavybarrel, silencer_sec1}, underbarrel {foregrip_sec1, m203}, siderail {flashlight_rail, lasersight_rail}, ammo {tracer, hp, ap}.
  - There is **no ACOG**; the magnified optics are `optic_elcan`, `optic_po4x24`, `optic_scope_7x` and `optic_scope_mk4`.
- **Networked weapon state:**
  - `DT_INSWeapon`: `m_hWeaponDefinitionHandle`, `m_hAttachedTo`, `m_bLaserOn`, `m_bFlashlightOn`, `m_iClip2`, ….
  - `DT_LocalActiveINSWeaponBase`: `m_upgradeSlots`, `m_iReloadState`, `m_DeployTimer`, `m_HolsterTimer`, `m_nQueuedAttack`, `m_iAmmoBelt`, `m_meleeSwingTimer`, `m_bChargingBayonet`, ….
  - `DT_LocalActiveINSWeaponBallistic`: `m_iActiveFiremode`, `m_bChamberedRound`, `m_bHammerDown`, `m_nBoltState`, `m_iBurstQueue`.
  - `DT_INSGrenadeBase`: `m_bPinPulled`, `m_fThrowTime`, `m_iGrenadeState`, `m_flCookThreshold`, ….
  - `DT_INSWeaponMeleeBase`: `m_iNextAttackIndex`, `m_bInSwing`, `m_swingTimer`.
  - `DT_INSWeaponRocketBase`: `m_flLaunchWaitTime`.
- **Weapon convars:** `sv_recoil_debug`, `sv_sway_debug`, `sv_debug_weaponsway`, `sv_bipod_min_dot 0.95`, `ins_bipod_view_length_{forward 22, up 28}`, `melee_combo_reset_time 1.2`, `sv_infinite_ammo 0`, `view_recoil_tracking 0.45`, `sv_allow_suppression 1`.

Weapons in the coop theater (resolved through `import`):

| Weapon | Class | Act table | RPM | Fire modes | Ammo | Rounds × max mags |
|---|---|---|---|---|---|---|
| m9 / model10 / m45 / makarov / m1911 | pistol | pistol | 600/380/600/700/600 | semi | 9x19 / .38 / .45 / 9x18 / .45 | 15/6/7/8/7 × 10 (model10 × 6) |
| m16a4 | rifle_controlled_fire | shortrifle | 780 | burst, semi | 556_stanag | 30 × 12 |
| m4a1 / mk18 | rifle_automatic_fire | shortrifle | 740 | semi, full | 556_stanag_m4 | 30 × 12 |
| galil / galil_sar | rifle_automatic_fire | rifle_ak | 650 | semi, full | 556_35box | 30 × 12 |
| akm / ak74 | rifle_automatic_fire | rifle_ak | 600/650 | semi, full | 762x38 / 545x39 | 30 × 12 |
| fal / l1a1 | rifle_automatic_fire | rifle_fal | 620 | semi, full / semi | 762x51_box_20rnd | 20 × 12 |
| mini14 | rifle_controlled_fire | rifle_ak2 | 720 | semi, burst, full | 556_box | 20 × 12 |
| m14 | rifle_controlled_fire | rifle_m14 | 710 | semi, full | 762x51_mag | 20 × 12 |
| m1a1 / sks | rifle_controlled_fire | rifle_ak2 | 600 | semi | 30_carbine / 762x38_clip | 15/20 × 12 |
| mp5 | smg | pdw | 900 | semi, burst, full | 9x19mm_smg | 30 × 12 |
| ump45 | smg | smg_foregrip | 600 | semi, burst, full | 45acp | 25 × 12 |
| mp40 / sterling / aks74u | smg | smg_magheld / sterling / rifle_ak | 500/600/700 | full / full / semi, full | 9x19 / 9x19 / 545x39 | 32/34/30 × 12 |
| m590 / toz | shotgun | shot | — | pump | buckshot | 8/6 × 48 |
| m249 / rpk | lmg | lmg / rifle_ak | 775/600 | full / semi, full | 556_m27 / 762x38_drum | 200/75 × 4 |
| m40a1 / mosin | sniper_rifle | bolt | — | bolt | 762x51 / 762x54 | 5 × 60 |
| rpg7 / at4 | launcher | launcher / launcher_at4 | — | — | no_carry | 1 |
| m203_he/smoke, gp25_he/smoke | launcher | shortrifle | — | — | grenade_* | 1 |
| m67 / f1 | grenade_frag | grenade | — | — | grenade_m67 / f1 | — |
| anm14 / molotov / p2a1 | grenade_incendiary | grenade / grenade / pistol | — | — | — | — |
| m18 / m84 | grenade_smoke / grenade_flash | grenade | — | — | — | — |
| c4_clicker / c4_ied | other_explosive | grenade | — | — | grenade_c4 | — |
| kabar / gurkha | melee | knife | — | — | — | — |

Explosives used by the plan:

| Explosive | Values |
|---|---|
| `grenade_m67` (`grenade_frag`) | `FuseTime 4`, `DetonateDamage 160`, `DetonateDamageRadius 750`, `RocketStartSpeed 2000` |
| `grenade_m18` (`grenade_smoke`) | `FuseTime 3.5`, particle `smokegrenade` |
| `grenade_molotov` (`grenade_aoe`) | `ImpactDetonation 1`, `DetonateDamage 100`, radius 240; area damage 18 every 0.44 s for 24 s, radius 240-260 |

### 2.7 Activities and third-person animation

- The INS2 server registers **11,276** activities with fixed IDs (`ACT_RESET 0` … `ACT_MP_DEATH_CRUSH_PRIMARY 11276`) in one 191 KB function at `S:0x18003aaf0`. 881 of the names already exist in the repo (`src/game/shared/ai_activity.h`, `src/game/shared/l4d2/terror_activity_names.inc`); 10,395 are INS-only.
- Player models `models/characters/security_{light,standard,heavy}.mdl` (IDST v49, 79 bones, 1 local sequence) include `animations_player_{a..e}.mdl`: 2,275 sequences and 1,524 unique activities. Pose parameters are `body_pitch`, `body_yaw`, `body_height`, `move_y` and `move_x`. There are no `ACT_TERROR_*` activities.
- Activity names are `ACT_<base>_<ACT_TABLE>` with 225 bases and 17 act tables (`pistol`, `shortrifle`, `rifle_ak`, `rifle_ak2`, `rifle_fal`, `rifle_m14`, `pdw`, `smg_foregrip`, `smg_magheld`, `sterling`, `shot`, `lmg`, `bolt`, `launcher`, `launcher_at4`, `grenade`, `knife`), plus `rifle_clip` variants. 59 model activities are not in the server registry, so they resolve as model-private activities.
- Both animstates derive from `CMultiPlayerAnimState` (L4D2: `src/game/shared/l4d2/player/terror_playeranimstate.h:20`), so they can be swapped where the animstate is created: server `terrorplayer.cpp:408`, client `c_terrorplayer.cpp:333`.

### 2.8 Client: input, view, scopes, HUD

- **Input commands:** `+leanleft`, `+leanright`, `+sprint`, `+toggle_sprint`, `+walk`, `+toggle_walk`, `+duck`, `+toggle_duck`, `+prone`, `+stance`, `+firemode`, `+zoom`, `+toggle_zoom`, `+zoom_in/out`, `+special1/2`, `+alt1/2`, `+grenade1/2`, `+compass` (registrations `C:0x180016467`…`0x18002debb`).
- **Hold vs toggle:** `cl_sprint_hold`, `cl_crouch_hold`, `cl_walk_hold` and `cl_ironsight_hold` are all `"Legacy setting, no longer used."` (`C:0x180021358`…`0x180021418`); the earlier plan was wrong to rely on them. Hold and toggle are separate commands instead.
- **Stock binds** (`cfg/config_default.cfg`): SHIFT `+sprint`, ALT `+toggle_walk`, CTRL `+duck`, Z `+prone`, MOUSE2 `+toggle_zoom`, MOUSE3 `+special1`, X `+firemode`, Q/E `+leanleft/right`, F `+use`, M `changeinventory`.
- **View convars:** `viewmodel_fov 56`, `cl_viewmodelfov 50`, `fov_desired 90`, `cl_ads_fov_scale 1`, `cl_ads_weapon_fov_scale 1`, `cl_freeaim 1`, `cl_freeaim_distance -1`, `cl_bipod_auto 1`, `cl_zoom_sensitivity*`.
- **Scope PiP (not ported):** render targets `_rt_Scope`, `_rt_ScopeLow` and `_rt_ScopeHud` (`C:0x1802f4c90`); proxy binding `C:0x1802f42e0` (falls back to `vgui/black`); per-frame scope view `C:0x1802f6820` (`scope_origin`/`scope_align` attachments); `CScopeSkyBoxView` `C:0x1802f4be0`; `mat_scope_fancy 1`, `mat_scope_render_quality 3`. The lens material's `Scope`/`ScopeGeometry` proxies need a client-side stand-in; what the stock game shows on the lens without the PiP pass is **[M0]** (capture with `mat_scope_fancy 0`).
- **HUD:** INS2 `scripts/hudlayout.res` has 45 elements, including `HudDamageIndicator`, `CHudWeaponInfo_FireMode`, `CHudWeaponInfo_ClipCount` and `HudWeaponSelection`. `cl_hud_damageindicator_{alpha 0.5, scale 0.7, time 1}`, `cl_hud_firemode_show_always 0`.
- **Name collisions:** L4D2 also declares `CHudDamageIndicator`, `CHudWeaponSelection`, `CHudWeapon` and `CHudScope` (`src/game/client/l4d2/hud`). The INS2 classes get distinct C++ names in `ins2/hud`, and the L4D2 elements are hidden for INS-controlled players.
- **Crosshair and legs:** the L4D2 crosshair is `src/game/client/l4d2/hud/hud_terror_crosshair.cpp`; first-person legs are `cl_fp_legs` (`src/game/client/l4d2/player/c_terror_fp_legs.cpp:18`).

### 2.9 Content

- **VPKs:** materials 9,969, misc 1,034, models 9,651, particles 39, sound 10,718; **31,411** files in total.
- **Models:** 2,442 `.mdl` files. 283 are under `models/weapons`, 176 of them under `upgrades/`. Hands: `v_hands_sec_{l,m,h}`, `v_hands_ins_{l,m,h}` and `v_hands_vip`. `v_m4a1.mdl` has 89 bones and 93 sequences.
- **Materials:** 227 VMTs under `materials/models/{weapons,player,hands}`: VertexLitGeneric 193, UnlitGeneric 14, EyeRefract 10, Patch 10. No `Refract` (an earlier claim). The INS2 `game_shader_dx9.dll` shaders are not needed.
- **Sounds:**
  - `scripts/game_sounds_manifest.txt` lists 9 files. The weapon script `scripts/ins_sounds_weapons.txt` (548 entries, 161 with `soundentry_version 2`) loads through the theater `core.precache`.
  - Stack imports: `INS_limit_start` 100, `INS_update_weapon` 99 (plus 21 lowercase), `INS_distance_weapon_start` 60, `INS_speed_of_sound` 40, `INS_limit_start3` 31.
  - Templates live in `scripts/sound_operator_stacks.txt`. `INS_update_weapon` crossfades the near entry from volume 1 to 0 between 1500 and 2500 units (exponent 1.2). `INS_distance_weapon_start` starts the `…Distant` entry (for example `Weapon_M4a1.SingleDistant`, 110 dB). `INS_speed_of_sound` delays by distance / 9002.62 u/s. `INS_limit_start`/`INS_limit_start3` cap each entity at 2 or 3 live copies.
  - Nothing in `src/` parses `soundentry_version` or `operator_stacks` (grep, 0 hits).
- **Particles:**
  - 36 manifest entries; weapon PCFs are `weapon_fx.pcf`, `weapon_fx_ins.pcf`, `weapon_fx_ins_b.pcf`, `weapon_fx_tracers.pcf`, `explosion_fx_ins{,_b}.pcf` and `ins_smokegrenade.pcf`. The headers read `<!-- dmx encoding binary 5 format pcf 2 -->`.
  - The repo normalizer accepts only encodings 3 and 4 (`src/game/shared/l4d2/effects/terror_particle_parse.cpp:311-312`).
- **Localization:** `resource/insurgency_english.txt` (UTF-16, 1,103 keys).

### 2.10 L4D2 coupling (repo)

| Point | Location |
|---|---|
| Player binding | `LINK_ENTITY_TO_CLASS( player, CTerrorPlayer )` `src/game/server/l4d2/player/terrorplayer.cpp:135`; `IMPLEMENT_SERVERCLASS_ST( CTerrorPlayer, DT_TerrorPlayer )` `:206`; client `IMPLEMENT_CLIENTCLASS_DT( C_TerrorPlayer, … )` `src/game/client/l4d2/player/c_terrorplayer.cpp:135`; `CTerrorPlayer : CCSPlayer` `terrorplayer.h:72`; `C_TerrorPlayer : C_CSPlayer` `c_terrorplayer.h:30` |
| Movement global | `s_TerrorGameMovement` / `g_pGameMovement` / `EXPOSE_SINGLE_INTERFACE_GLOBALVAR` `src/game/shared/l4d2/player/terror_gamemovement.cpp:66-68`; `CTerrorGameMovement : CCSGameMovement` `terror_gamemovement.h:18`; L4D2 ladder `terror_gamemovement.cpp:1656` |
| Survivor model | `GetTerrorSurvivorModelForCharacter` `terrorplayer.cpp:1400-1406`, `cs_player.cpp:1092`; transition `ModelName` `terrorplayer_transition.cpp:429` |
| Weapons | `CTerrorWeapon : CWeaponCSBase` `src/game/shared/l4d2/weapons/terror_weapon.h:93`. 126 files under `l4d2/` mention `CTerrorWeapon`/`GetWeaponID`/`ToTerrorWeapon`: shared weapons 56, server player 19, bots 7, client HUD 7, weapons (server 6, client 5), stats 5, vscript 3, server entities 3, shared player 3, client player 3, director 2, effects 4, infected 1, gamerules 1, client entities 1. The plan's "~80" was low. |
| Spawning | `CWeaponSpawn` replacement `weapon_spawn.cpp:305`; give `:429`; `CreateEntityByName` `:980`; `weapon_item_spawn`/`upgrade_spawn` `item_spawners.cpp:33,52,125,184`; Director `director_item_manager.cpp:310,1005` (`CollectHealingItems :253`, `UpdateHealingItems :326`, `ConvertPillsToKits :420`, `SelectConfigurableWeapons :587`) |
| Ammo pile | `CWeaponAmmoSpawn::Use` `weapon_spawn.cpp:823`; `CWeaponSpawn::Use` refills with `GiveAmmo( MaxCarry )` `:458-525` |
| Pipe-bomb lure | `CDirector::UpdatePipeBombs` collects `pipe_bomb_projectile` by class name every 1 s, `src/game/server/l4d2/director/director_frame.cpp:634-642` |
| Bile lure | `CVomitJarProjectile::SplashBile` `vomitjar_projectile.cpp:192`; `CTerrorPlayer::OnHitByVomitJar :265`; `Infected::OnHitByVomitJar :303` |
| Incap / ledge | `CTerrorPlayer::OnIncapacitated` `terrorplayer_health.cpp:124`; `PrepareLedgeGrab :422`, `GrabLedge :447`; `EquipIncapacitatedWeapon` `terrorplayer_inventory.cpp:404` |
| Rescue closet | `CSurvivorRescue` `src/game/server/l4d2/entities/survivor_rescue.cpp:24`, `InputRescue :259` |
| Shove | `CTerrorPlayer::TraceTerrorShove` `terrorplayer_combat.cpp:155`, `OnShove` `terrorplayer_ability.cpp:117`, `InfectedBehavior::OnShoved` `infected_behavior.cpp:864` |
| Transitions | `SaveTransitionData` / `RestoreTransitionData` `terrorplayer_transition.cpp:290,400` |
| Fall damage | L4D2 `fall_speed_safe 560`, `fall_speed_fatal 720` `src/game/server/l4d2/gamerules/terror_gamerules_damage.cpp:20-21` (the same thresholds as INS2); `IgnoreFallDamage` inputs `terrorplayer.cpp:383-384` |
| Launcher | The Windows x64 launcher preloads a hard-coded `<exe dir>\mod_l4d2\bin\x64\server.dll` to install the BSP21 hooks (`src/launcher_main/main.cpp:622`, inside `#if defined( _WIN64 ) && defined( L4D2 )` `:612`). It already parses the wide command line for `-dx9`/`-ivpphysics` (`:493-507`). `GetDefaultGameName` (`:309-317`, exe name without extension) is compiled only for 32-bit (`:370`). `GetExecutableModName` (`:738-777`) is POSIX-only. |
| Earlier attempt's output | `src/l4i2.sln`; `src/game/{client,server}/{client,server}_win64_l4i2.vcxproj*`, `*_l4i2.vpc.vpc_cache`, `_vpc_/manifest_*_l4i2`, `Release_left4insurgency2/`; `src/gameui_mod/gameui_mod_win64_l4i2.vcxproj*`. All untracked or ignored (`.gitignore:91` `Release_*/`). |

### 2.11 Corrections to the previous plan

| Earlier claim | Corrected value |
|---|---|
| `cl_sprint_hold`/`cl_crouch_hold`/`cl_walk_hold` drive hold/toggle | They are legacy no-ops; hold and toggle are separate `+toggle_*` commands (§2.8) |
| Fall thresholds differ from L4D2 (risk) | Both use 560/720 (§2.2, §2.10); the risk is dropped |
| Gear used only for weight and stamina | Gear also chooses the player model, the hands, extra magazines and armor damage (§2.5) |
| ACOG in the M7 gate | INS2 has no ACOG; the gate uses `optic_elcan` |
| `Refract` among model shaders | Not present (§2.9) |
| About 80 coupled files | 126 (§2.10) |
| PiP scopes on DX12 | Dropped by user decision (no in-scope zoom) |
| `game/left4insurgency2` | Kept: `game/left4insurgency2`, no `mod_` prefix (user decision) |

## 3. Architecture

```mermaid
graph TD
  BMP[CBaseMultiplayerPlayer] --> CS[CCSPlayer] --> TP[CTerrorPlayer] --> IP["CINSPlayer (ins2/)"]
  IP --> SB["SurvivorBot = NextBotPlayer&lt;CINSPlayer&gt; (#if)"]
  IP -->|survivor team, alive, not pinned| INS[INS2 movement / weapons / animstate / HUD]
  IP -->|infected or pinned| L4D[CTerrorPlayer + CTerrorGameMovement paths]
  SB -->|decisions| SI[L4D2 SurvivorIntention / behaviors]
  SB -->|aim, locomotion| BB["INS2 bot body + locomotion (ins2/bots)"]
  CGM[CGameMovement] --> CSGM[CCSGameMovement] --> TGM[CTerrorGameMovement] --> IGM["CINSGameMovement (ins2/)"]
  CBCW[CBaseCombatWeapon] --> IW["CINSWeapon (ins2/)"] --> IWB[Ballistic / Melee / Rocket / Grenade]
  CBCW --> WCS[CWeaponCSBase] --> TW[CTerrorWeapon: claws, carryables, L4D2 items]
```

- **Player.** Under `INSURGENCY2`, `CINSPlayer : CTerrorPlayer` is bound to `player`; `CTerrorPlayer`'s `LINK_ENTITY_TO_CLASS` (`terrorplayer.cpp:135`) moves inside `#if !defined( INSURGENCY2 )`. Every ported override first checks `IsINSControlled()` and otherwise calls `BaseClass` (L4D2). INS2 bodies call `CBaseMultiplayerPlayer::`/`CBasePlayer::` where the binary calls its base; they route through `CTerrorPlayer` only at the §4 M6 integration points. `CINSPlayerShared` is a member, as in INS2. `C_INSPlayer : C_TerrorPlayer`; INS2's own client class sits directly on `C_BasePlayer`, so its base calls map to `C_BasePlayer::`.
- **Movement.** `CINSGameMovement : CTerrorGameMovement` replaces the global at `terror_gamemovement.cpp:66-68` under `#if`. The 33 INS2 overrides apply to INS-controlled players and call `CGameMovement::` for base behavior. These L4D2 paths are delegated: pinned, staggered and tongue-dragged states; survivor/infected collision (`PlayerSolidMask`, `terror_gamemovement.cpp:212`); the L4D2 ladder at `:1656` where INS2's ladder (slot 43) differs. INS2's own `CFuncElevator` handling (slot 74) is compared against L4D2 elevator riding in M4.
- **Weapons.** The INS2 hierarchy derives from `CBaseCombatWeapon`, as in the binary, with `CINSViewModel`, upgrade bonemerge models and theater-driven definitions. L4D2 carryables (gascan, propane, oxygen, fireworks, cola, gnome) and mounted guns stay `CTerrorWeapon`/L4D2 entities. A carryable occupies the hands with its L4D2 viewmodel and cannot be switched away from, as in L4D2.
- **Client.** `CINSInput`, prediction, `CINSPlayerAnimState` for every INS-controlled survivor (bots included, fed from networked `DT_INSPlayerShared`), INS2 HUD elements and `ClientModeINSNormal` features layered onto `ClientModeTerror`. L4D2 FP legs (`cl_fp_legs`) and the terror crosshair are off for INS-controlled players.

## 4. Work breakdown and exit gates

### M0 — Evidence base and stale-artifact cleanup

- Delete the earlier attempt's generated files (§2.10, last row).
- IDA scripts, committed under `src/game/shared/ins2/evidence/` (scripts only). They regenerate their dumps on demand. Results are recorded in `L4I2_LEDGER.md`; the dump output itself is not committed or kept on disk (rule 8).
  - RTTI → vtable slot tables for every class in §2.1, with slots named by aligning shared base slots against the CS:GO-branch base vtables (`CGameMovement S:0x1805e8800`, `CBasePlayer S:0x180619f20`, `CBaseCombatWeapon S:0x180593138`).
  - The ConVar scanner (pattern: `lea r8` default, `lea rdx` name, `lea rcx` object, `mov r9d` flags; constructors `S:0x180453e90`, `0x180454110`, `0x180453fb0`, `0x180453f20`, `0x180454060`; 1,782 registrations in the server) extended to min/max.
  - SendProp decoding (types, bits) for the tables in §2.3 and §2.6; prediction descriptors.
  - The activity table from `S:0x18003aaf0` (11,276 name/ID pairs).
  - The server-side weapon-definition parser and the code defaults for the theater keys the files leave unset (§2.2).
  - Names for the `CINSNextBot` input slots 558-571.
- Stock captures from INS2: a local coop checkpoint listen server with bots, using `sv_debug_stamina 1`, `sv_recoil_debug 1`, `sv_sway_debug 1`, `cl_showpos 1` and `con_logfile`.
  - **S1 movement:** effective walk/run/sprint/crouch/prone speeds at the default coop gear weight; acceleration to sprint; stamina drain and regen; jump; slide; lean offsets.
  - **S2 ladders and falls:** ladder climb speed; fall damage at 600/650/720 u/s.
  - **S3 M4A1:** shot interval (theater 740 RPM → 81.08 ms); recoil sequence for 8 shots; ADS enter/exit; partial-mag and empty reloads.
  - **S4 grenades:** M67 cook and throw, 4 s fuse; M18 3.5 s; molotov impact.
  - **S5 melee:** Kabar swing timing and combo reset 1.2 s.
  - **S6 theater:** a `listtheateritems` dump.
  - **S7 bots:** INS2 bot sprint/walk/prone hold timing.
  - **S8 scopes:** what the lens shows with `mat_scope_fancy 0`.
- Results go in `L4I2_LEDGER.md`, in the L4D2 ledger's format (observed / supported inference / unresolved).
- **Gate:** dumps are reproducible from the scripts; the ledger holds S1–S8.

### M1 — Build target and game folder

- VPC:
  - `"L4I2"` goes into `$Games` (`default.vgc`) and `projects.vgc`.
  - The 624-line `client_l4d2.vpc` and 903-line `server_l4d2.vpc` file lists move unchanged into `client_l4d2_files.vpci`/`server_l4d2_files.vpci`.
  - `client_l4i2.vpc`/`server_l4i2.vpc` set `GAMENAME "left4insurgency2"`, include those lists, add the `ins2/` folders and `L4D2;NEXT_BOT;INSURGENCY2`. M0 deletes the earlier attempt's `Release_left4insurgency2/` intermediates before the first build, because the new projects reuse that folder name.
  - `launcher_main_l4i2.vpc` sets `OUTBINNAME "left4insurgency2"` and `L4D2;INSURGENCY2;MOD_APPID=243750`. The output is `left4insurgency2_win64.exe`.
  - The launcher derives the server.dll path at `main.cpp:622` for every build, replacing the hard-coded `mod_l4d2`:
    1. In the existing wide-argument loop (`:499-507`), take the value after `-game`, if one is given.
    2. Otherwise use the exe file name: drop the extension, then the trailing `_win64` (`left4insurgency2_win64.exe` → `left4insurgency2`; `mod_l4d2_win64.exe` → `mod_l4d2`).
    3. A relative game name resolves against the exe directory (`pRootDir`, `:544`); an absolute `-game` path is used as is. The path is `<game>\bin\x64\server.dll`.
    4. If that file does not exist, show the existing `Launcher Error` message box with the full path. Do not fall back to another mod's server.dll.
  - Whether the closed `launcher.dll` picks the same game folder when `-game` is absent is checked at the M1 gate. If it does not, the documented launch line passes `-game left4insurgency2`, and the server.dll path above still agrees with it.
  - `gameui_mod` builds for L4I2 as it does for L4D2 (`projects.vgc:127`).
- `game/left4insurgency2`:
  - `gameinfo_template.txt` copies the L4D2 search paths, then adds the five INS2 `_dir.vpk`s at lower priority, so L4D2 wins name collisions.
  - The mod holds `cfg/config_default.cfg` with the INS2 binds from §2.8 and a merged `hudlayout.res`, `particles_manifest.txt` and `game_sounds_manifest.txt`. Localization adds `insurgency_english.txt`.
- **Gate:**
  - `/l4d2` and `/l4i2` build.
  - The `/l4d2` preprocessor output of every touched shared file equals `master`'s.
  - `left4insurgency2_win64.exe` launches `c1m1_hotel`, with and without `-game left4insurgency2`, and plays as stock L4D2 (no `ins2/` code active). The BSP21 hooks install from `game/left4insurgency2/bin/x64/server.dll`.
  - `mod_l4d2_win64.exe` still preloads `game/mod_l4d2/bin/x64/server.dll`.

### M2 — Theater

- Port the loader and selection (`S:0x180384200`, `S:0x1802a8c60`, `mp_theater_override`, `ins_reloadtheater`), including `#base`/`import` resolution and `?nightmap` conditionals.
- Port the section parsers: `player_settings` (`S:0x18038ad60`, every key in §2.2), `ammo`, `explosives`, `player_gear`, `weapons`, `weapon_upgrades`. `teams` and `player_templates` are parsed but unused.
- Client and server parse the same files (client weapon parser `C:0x180317ae0`).
- **Gate:** a field dump of every parsed weapon, upgrade, explosive, ammo, gear and player-settings entry for `default_checkpoint` matches the S6 stock dump.

### M3 — Player

- `CINSPlayer`/`C_INSPlayer` with the netprops in §2.3, `CINSPlayerShared`, and the overrides in §2.3 (Spawn, TraceAttack, OnTakeDamage, Event_Killed, use, run command, footsteps, pain sounds).
- Spawn equipment: `weapon_m9` + `weapon_kabar` with random attachments; then pickups.
- Gear per survivor slot (proposed; edit before M3):

  | Survivor slot | Gear | Model / hands |
  |---|---|---|
  | Nick / Bill | `sec_light_armor` + `sec_chest_carrier` | `security_standard` / `v_hands_sec_l` |
  | Rochelle / Zoey | `sec_chest_rig` | `security_light` / `v_hands_sec_l` |
  | Coach / Francis | `sec_heavy_armor` + `sec_chest_carrier` | `security_heavy` / `v_hands_sec_h` |
  | Ellis / Louis | `sec_light_armor` + `sec_chest_rig` | `security_standard` / `v_hands_sec_l` |

- Damage by theater hitgroups; no incap. `OnIncapacitated` (`terrorplayer_health.cpp:124`) and `PrepareLedgeGrab` (`:422`) short-circuit to death or no-op under `#if`. The L4D2 survivor character identity is kept for map logic, rescue closets, outro and voice. `IgnoreFallDamage` inputs keep working.
- INS2 activities: register the 10,395 INS-only names after L4D2's list under `#if`; INS2 code refers to them by name-resolved IDs, not INS2's fixed numbers.
- `CINSPlayerAnimState` server and client, created at `terrorplayer.cpp:408` and `c_terrorplayer.cpp:333` for INS-controlled players.
- **Gate:** on `c1m1_hotel`, a human and a bot spawn as Security soldiers with the gear-mapped models. Third-person idle, run and crouch play INS2 sequences. A survivor dies at 0 HP; a rescue closet respawns them.

### M4 — Movement and input

- `CINSGameMovement`: the 33 overrides in §2.2 plus the §3 delegations.
- `CINSInput`: the §2.8 commands and IN_* bits (**[M0]**), freeaim, `+firemode`, `+special1` (bipod).
- Prediction tables.
- Survivor-bot locomotion: `SurvivorLocomotion` speeds become the theater speeds; `CINSBotLocomotion` button holds (sprint, walk, prone) with the §2.4 convars.
- **Gate:**
  - S1/S2 values match stock within one tick, for a human and for a bot.
  - Every ladder on c1m1–c1m4 is climbable by humans and bots.
  - The c1m1 elevator works.
  - Wading through a horde behaves as in L4D2.
  - No prediction errors (`cl_showerror 2`) on a listen server or with a second client.

### M5 — Weapons

- `CINSWeapon`, `CINSWeaponBallistic` (32 overrides: firemodes, recoil, sway, freeaim, ironsight and focus, bipod, penetration with `BulletPenetrationPower`), `CINSWeaponMeleeBase` (+ L4D2 shove through `TraceTerrorShove`), `CINSWeaponRocketBase`, `CINSGrenadeBase` and the `grenade_*`/`rocket` projectiles, `CINSViewModel`.
- Magazine-based ammo per `ammo_clip` and gear `extra_ammo`.
- Attachments:
  - Upgrades are bonemerged `viewmodel_attachments`/`world_attachments`; `fallback_for_slot` models apply when a slot is empty.
  - Random set on spawn: for each of optics, barrel, underbarrel, siderail, ammo and magazine, pick uniformly among "none" and the upgrades whose `allowed_weapons` lists the weapon, whose `team_access` includes `security` after the coop overrides, that are not `IsBase`, and that respect `lock_slot`.
  - `attach_weapon` upgrades (M203/GP25) create their launcher weapon, as stock does.
- Optics without PiP: ADS uses `optics_fov_override` `fov_wpn_ironsight`/`fov_plr_ironsight`. `fov_wpn_scope`, `_rt_Scope*` and `CScopeSkyBoxView` are not ported. The lens proxy shows the S8 result.
- PCF encoding 5 / format 2 support in `terror_particle_parse.cpp` (under `#if`), plus an operator audit against SDK2013's particle operators.
- All 46 theater weapons are spawnable with `give`.
- **Gate:** S3–S5 match stock: shot interval, recoil sequence, reload timings, ADS time, fuse and melee timing.

### M6 — L4D2 integration (`#if` blocks in `l4d2/`; mapping tables in `ins2/`)

- Spawn mapping (table below), applied at `weapon_spawn.cpp:305/429/980`, `item_spawners.cpp:125/184` and `director_item_manager.cpp:310/1005`.
- Ammo piles (`weapon_spawn.cpp:823`): refill every carried weapon to its magazine count, plus the health restore.
- Medical items are removed: the healing-item paths in `director_item_manager.cpp:253-465` and the medical `weapon_*_spawn` classes. `upgrade_spawn` (`item_spawners.cpp:52`) is removed; INS2 attachments replace it.
- Lures:
  - Live `grenade_frag` projectiles from `weapon_m67` join `m_pipeBombs` in `CDirector::UpdatePipeBombs` (`director_frame.cpp:634`) during their fuse.
  - M18 detonation calls the `SplashBile` path (`vomitjar_projectile.cpp:192`) at the cloud origin.
- Audit the 126 `CTerrorWeapon`/`GetWeaponID` files (§2.10) behind `ToINSWeapon`/`ToTerrorWeapon` checks.
- Survivor bots: weapon choose, aim, fire, reload and pickup in the six bot files (§2.4), with INS2 burst and recoil handling (`bot_attack_burst_*`, `bot_recoil_multiplier`).
- Transitions: weapon, magazine, upgrade-set and gear state in `SaveTransitionData`/`RestoreTransitionData` (`terrorplayer_transition.cpp:290,400`).
- **Gate:** complete c1 (Dead Center) with 4 humans, and again with 1 human + 3 bots: gascan finale, SI attacks, tank, rescue closets, map transitions keeping weapons and attachments.

### M7 — Client presentation

- INS2 HUD elements (clip count, firemode, weapon selection, damage indicator) inside the kept L4D2 HUD. The L4D2 `CHudWeapon`, `CHudWeaponSelection`, `CHudDamageIndicator`, `CHudScope` and terror crosshair are hidden for INS-controlled players.
- INS2 third-person animation for remote players and bots.
- The sound flattening tool and its output in `game/left4insurgency2/scripts`. Client playback reproduces the §2.9 near/distant crossfade (1500–2500 u), the speed-of-sound delay and the per-entity limits.
- **Gate:**
  - Screenshots: HUD, ADS with `optic_elcan` and with `optic_kobra` (no PiP), third person of a bot.
  - Near and distant M4A1 sounds play at 1000 u and 3000 u.

### M8 — Fidelity closure

- Re-run S1–S8; every ledger row is observed or supported.
- `/l4d2` regression: c1m1 smoke and the preprocessor-diff gate.

### Spawn mapping (all names verified in `default_weapon.theater`; edit before M6)

| L4D2 | INS2 |
|---|---|
| `pistol`, `pistol_magnum` | `weapon_m9`, `weapon_model10` |
| `smg`, `smg_silenced`, `smg_mp5` | `weapon_ump45`, `weapon_mp5` + `barrel_silencer_sec1` (forced; other slots random), `weapon_mp5` |
| `pumpshotgun`, `shotgun_chrome` | `weapon_toz`, `weapon_m590` |
| `autoshotgun`, `shotgun_spas` | `weapon_m590` |
| `rifle`, `rifle_ak47`, `rifle_desert`, `rifle_sg552` | `weapon_m16a4`, `weapon_akm`, `weapon_fal`, `weapon_galil` |
| `rifle_m60` | `weapon_m249` |
| `hunting_rifle`, `sniper_military` | `weapon_mini14`, `weapon_m14` |
| `sniper_scout`, `sniper_awp` | `weapon_mosin`, `weapon_m40a1` |
| `grenade_launcher` | `weapon_rpg7` |
| `melee` (any), `chainsaw` | `weapon_kabar` / `weapon_gurkha` |
| `molotov`, `pipe_bomb`, `vomitjar` | `weapon_molotov`, `weapon_m67`, `weapon_m18` |

Not mapped: `weapon_m4a1`, `mk18`, `ak74`, `aks74u`, `l1a1`, `galil_sar`, `m1a1`, `sks`, `mp40`, `sterling`, `rpk`, `at4`, `f1`, `anm14`, `m84`, `p2a1`, `c4_*`, `m45`, `makarov`, `m1911` (available through `give`).

## 5. Risks

- **No incap with SI pins.** A pinned survivor dies instead of going down. This follows from the stock INS2 health decision.
- **Carryables use L4D2 viewmodels**, without INS2 hands.
- **Activity ID space.** INS2 code uses fixed IDs up to 11,276. The port must name-resolve them at registration; a missed remap plays the wrong sequence silently. M3 checks this with an activity-name round-trip assert in debug builds.
- **CS:GO-branch base classes** have different virtual sets from SDK2013 (`CBasePlayer` 506 slots in INS2). M0 slot alignment keeps the override mapping correct; netprop and convar parity check it.
- **PCF format 2** may use operators SDK2013 lacks; muzzle and explosion effects would then need substitutes, each recorded in the ledger.
- **Bots and INS2 speeds.** L4D2 bot pathing assumed 230 u/s runs; INS2 run is 170 with sprint 288 limited by stamina. Bots may fall behind humans; M4 measures follow distance on c1m1–c1m4.

## 6. Verification rules

- **L4D2 isolation.** A script preprocesses (`cl /P`) every non-`ins2/` file changed on this branch with the `/l4d2` defines and diffs the result against `master`. Any difference fails, except in `src/launcher_main/main.cpp` (§1, shared-code edits).
- **Ledger rows.** Each ported function cites its address (as in §2) and the scenario that confirms it.
- **Builds.** Every milestone gate builds `/l4d2` and `/l4i2`. Runtime checks run on `game/left4insurgency2`.
