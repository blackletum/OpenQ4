# Arena Campaign difficulty audit

[Issue #320](https://github.com/openQ4/openQ4/issues/320) · Windows x64 · December 2026

**Tier 3 Match 2 combines scarce equipment with a scoring disadvantage.** A player can take a tier's first three matches in any order but must win all three to reach the duel. In this match, the player competes with five bots for equipment while the other team can score by killing either ally. Lowering the difficulty weakens the player’s two allies as well as the three opponents. Voss keeps his extra skill step on every setting below Impossible.

## How the ladder changes

| Tier | What changes for the player |
| --- | --- |
| 1 | Bagby stays at skill 1 through Veteran in the opener. The first Team DM gives the player two skill 2 allies on Veteran and puts one skill 1 opponent on the other side. Sorg is already a teammate before his skill 2 duel. |
| 2 | DM adds no offset. Red Rover rewards converting opponents. Clan Arena makes a death cost the rest of the round. On Veteran, Marsh plays at skill 3 on the player's side in both opening team lineups and then becomes the skill 3 boss. |
| 3 | Four equal DM opponents give way to 3v3. Voss joins the opposing side at the next tier’s skill and stays there through Clan Arena. In Team DM the opponents can score repeatedly off the same respawning ally. Clan Arena starts with equipment and limits each player to one life per round. In the duel, only the player's deaths can feed Voss. |
| 4 | Voss loses the bonus and becomes an ally in Team DM. Rhodes, one step below the tier, is now on the opposing side there. Red Rover starts with the opposite bias, pairing the player with Rhodes and putting a boosted Kane across from them. Sledge reaches skill 5 on Veteran. |
| 5 | The player starts Team DM and Clan Arena alongside Morris, the only bot below skill 5 on Veteran. In DM his penalty helps the player. Makron and Sledge share a numeric ceiling, but [Makron's profile](../../content/baseoq4/pak0/botfiles/characters/makron.bot) reduces reaction time and aim tremor, and the final duel asks for 20 frags instead of 18. |

The [campaign](../../content/baseoq4/pak0/arena/openq4_campaign.cfg) uses five difficulty settings. [ArenaCampaign.cpp](../../src/framework/ArenaCampaign.cpp) adds the difficulty shift (−2 through +2) and the bot's offset to the match base skill, limits the result to 1–5 and spawns the bot at that exact skill. There is no random skill spread. Bot decisions and match outcomes still vary.

Read each roster left to right in campaign order. Each digit is one bot’s skill. In the standard six-player lineup the player starts on Marine. [Bot slots](../../src/game/bots/Bot.cpp) 2 and 4 are allies. Slots 1, 3 and 5 are opponents. Red Rover changes teams during play. Limits show the configured frags (f) or rounds (r) and minutes. Round modes apply their own win rules.

| Match | Map | Mode | Limit / min | Training | Rookie | Veteran | Nightmare | Impossible |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1.1 | mp/q4dm11v1 | Duel | 8f / 6 | 1 | 1 | 1 | 2 | 3 |
| 1.2 | mp/q4dm2 | DM | 12f / 7 | 111 | 111 | 121 | 232 | 343 |
| 1.3 | mp/q4dm3 | Team DM | 15f / 8 | 11111 | 11111 | 12222 | 23333 | 34444 |
| 1.4 | mp/q4dm4 | Duel | 10f / 7 | 1 | 1 | 2 | 3 | 4 |
| 2.1 | mp/q4dm5 | DM | 15f / 8 | 111 | 111 | 222 | 333 | 444 |
| 2.2 | mp/q4dm6 | Red Rover | 4r / 8 | 11111 | 11121 | 22231 | 33342 | 44453 |
| 2.3 | mp/q4dm7 | Clan Arena | 4r / 8 | 11111 | 11221 | 22331 | 33442 | 44553 |
| 2.4 | mp/q4tourney1 | Duel | 12f / 8 | 1 | 2 | 3 | 4 | 5 |
| 3.1 | mp/q4dm8 | DM | 18f / 9 | 1111 | 2222 | 3333 | 4444 | 5555 |
| 3.2 | mp/q4dm9 | Team DM | 20f / 9 | 11112 | 22223 | 33334 | 44445 | 55555 |
| 3.3 | mp/q4dm11 | Clan Arena | 5r / 9 | 11112 | 22223 | 33334 | 44445 | 55555 |
| 3.4 | mp/q4dm11v1 | Duel | 15f / 9 | 2 | 3 | 4 | 5 | 5 |
| 4.1 | mp/q4xdm10 | DM | 20f / 10 | 2122 | 3233 | 4344 | 5455 | 5555 |
| 4.2 | mp/q4xdm13 | Red Rover | 6r / 10 | 21223 | 32334 | 43445 | 54555 | 55555 |
| 4.3 | mp/q4xdm11 | Team DM | 25f / 10 | 22221 | 33332 | 44443 | 55554 | 55555 |
| 4.4 | mp/q4xtourney2 | Duel | 18f / 10 | 3 | 4 | 5 | 5 | 5 |
| 5.1 | mp/q4xdm14 | Team DM | 30f / 12 | 33323 | 44434 | 55545 | 55555 | 55555 |
| 5.2 | mp/q4xdm15 | Clan Arena | 8r / 12 | 33323 | 44434 | 55545 | 55555 | 55555 |
| 5.3 | mp/q4dm11 | DM | 30f / 12 | 33323 | 44434 | 55545 | 55555 | 55555 |
| 5.4 | mp/q4xtourney1 | Duel | 20f / 12 | 3 | 4 | 5 | 5 | 5 |

**14 of 80 adjacent difficulty changes leave the entire roster unchanged.** Five are Training → Rookie, one is Rookie → Veteran, two are Veteran → Nightmare and six are Nightmare → Impossible. Training puts 39 of the 70 bot slots at skill 1. Impossible puts 50 at skill 5. The floor makes all of Tier 1 identical across the first two choices. The ceiling makes all of Tier 5 identical across the last two. Sledge and Makron both reach the ceiling on Veteran.

The skill limits are deliberate and documented in [the player guide](../user/arena-campaign.md). The lowest setting is called Training in English. “Recruit” in the report matches the Training numbers for this roster. On Rookie Voss is skill 3.

## What the extra step buys Voss

| Base trait | Skill 1 | 2 | 3 | 4 | 5 |
| --- | --- | --- | --- | --- | --- |
| Reaction (ms) | 460 | 418 | 320 | 220 | 140 |
| Aim settle (ms) | 240 | 216 | 170 | 110 | 60 |
| Aim anticipation | 0.50 | 0.63 | 0.85 | 0.92 | 0.97 |
| Aim tremor (degrees) | 4.2 | 3.5 | 2.1 | 1.2 | 0.5 |

The Veteran offset cuts base reaction by 100 ms and aim settling by 60 ms. The Training offset cuts them by 42 and 24 ms. A single step has different consequences at each difficulty. These are [base traits](../../src/game/bots/BotCharacter.cpp), before personality and situation. [Voss](../../content/baseoq4/pak0/botfiles/characters/voss.bot) favours the machine gun and railgun and scales down pursuit and aggression. An early lead for the opposing team cannot be attributed to Voss's aim alone.

## What happened in play

The staged Windows x64 OpenGL client launched Arena from the retained single-player menu into a private match with installed game data, five bots and one stationary human slot. Scores below are Marine–Strogg near 90 seconds of **match time**. The player did not fight back. These runs test how quickly a lead can build without the player's help. They cannot predict player win rates or the time a moving player needs to find a weapon.

| Match | Veteran allies | Veteran opponents | Placed weapons | Time | Score | Enemy progress |
| --- | --- | --- | --- | --- | --- | --- |
| 1.3 | 2, 2 | 1, 2, 2 | 6 | 88 s | 4–6 | 6/15 |
| 3.2 | 3, 3 | 3, 3, 4 | 7 | 84 s | 2–12 | 12/20 |
| 4.3 | 4, 4 | 4, 4, 3 | 10 | 87 s | 1–6 | 6/25 |
| 5.1 | 5, 4 | 5, 5, 5 | 5 | 88 s | 3–4 | 4/30 |

The first 3.2 score comes from the player rows at 7:36 remaining. The other three are from `openq4_reportMPState`. Pickup counts come from placed weapon entities in the installed maps after Team DM filtering. They say nothing about routes, line of sight or how many weapons are ready at a given instant.

In the first Veteran 3.2 run, Cortez died six times, Rhodes five and the player once. Bidwell scored six, Morris three and Voss three. A Nightmare run reached 2–11 by 81 seconds with ten ally deaths and two frags from Voss. Training reached 1–7 at 83 seconds with four ally deaths. The early losses in the report can happen. None of these samples reached the 20-frag limit.

### Where the weapons go

The live entity list includes all seven weapon pads. The map has two shotguns and one each of the rocket launcher, railgun, lightning gun, grenade launcher and hyperblaster. All six stock multiplayer weapon definitions in `pak022.pk4` set `respawn_Team DM` to 30 seconds. Arena explicitly turns off Weapon Stay. On a clean profile, `si_weaponRespawn 0` leaves that 30-second timer in force. [Item.cpp](../../src/game/Item.cpp) starts the timer on pickup. A bot that beats the player to the rocket launcher can deny it for a substantial part of a 20-frag match.

To isolate availability, a separate Veteran test protected the player from damage and moved them directly to the rocket launcher, railgun, first shotgun, lightning gun, grenade launcher, hyperblaster and second shotgun, in that order. Visits started 24–25 seconds into the match, 520 ms apart. Each pass started with the normal loadout. Each run recorded the server setting. At every stop the log confirmed the player's coordinates, health and inventory. The second shotgun could supply the shotgun if the first was gone. The measure counts new weapon types, so two shotguns cannot count twice.

| Rules | Pass 1 | Pass 2 | Rocket launcher on first stop |
| --- | --- | --- | --- |
| Stock, 30 seconds | 2/6 | 2/6 | Neither |
| 10 seconds | 3/6 | 3/6 | Neither |
| Weapon Stay | 6/6 | 6/6 | Both |

The table tests whether the player can collect a weapon **on arrival**. Real travel times, deaths on the way and competition across multiple respawn cycles still matter. With Weapon Stay, a player who already owns a weapon cannot refill ammo by taking it again.

### Does the rule change stop the early lead?

For a separate comparison, four Veteran games ran in the order stock, Weapon Stay, Weapon Stay, stock. Each used an ordinary stationary player with damage enabled. At four points in each game, roughly 6, 30, 59 and 86 seconds in, `openq4_reportMPState` recorded the score and equipment. A bot counted as equipped if it held at least one weapon beyond the starting pair.

| Rules | Last observation | Score | Voss frags | Equipped bot observations |
| --- | --- | --- | --- | --- |
| Stock | 84 s | 1–12 | 0 | 11/20 |
| Weapon Stay | 84 s | 2–11 | 5 | 16/20 |
| Weapon Stay | 88 s | 1–12 | 3 | 19/20 |
| Stock | 86 s | 1–10 | 3 | 12/20 |

Weapon Stay also helped bots collect gear. They held extra weapons in 35 of 40 observations, compared with 23 of 40 under stock rules. Each bot was sampled repeatedly, so these observations are correlated. The score ranges overlap. In the first stock game Bidwell and Morris each scored six while Voss scored none.

### What if Voss loses the bonus?

A second comparison used **ordinary private Team DM** on the same map. These games ran independently of the campaign. The match used a 20-frag limit, nine minutes, stock weapon timing and no Weapon Stay. The player stayed idle. The first four `addbot` commands added Bidwell, Cortez, Morris and Rhodes at skill 3. Voss joined last at skill 3 or 4. The join log and team assignments confirmed all five bots and both sides. Each game used a fresh profile.

| Voss skill | Server time at sample | Marine–Strogg | Voss frags |
| --- | --- | --- | --- |
| 3 | 96.5 s | 2–11 | 3 |
| 4 | 96.5 s | 2–13 | 4 |
| 4 | 94.7 s | 1–12 | 4 |
| 3 | 96.5 s | 1–17 | 2 |

The private server clock includes setup, so compare rows within this table. In the largest loss of ground, Bidwell and Morris scored 15 of 17 frags. Removing the bonus alone left room for a large early lead. These runs do not measure the size of Voss's effect on a moving player.

### Why both team headers read zero during the audit

On The Lost Fleet the server reported 4–6 and the player rows summed to 4–6. Both team headers showed 0. The old code passed team IDs to `GetTeamScore`, which [reads a player slot's teamplay awards](../../src/game/MultiplayerGame.h). [The scoreboard](../../src/game/MultiplayerGame.cpp) now reads `GetScoreForTeam`, the same totals [Team DM](../../src/game/mp/GameState.cpp) uses to decide the winner. The display fix leaves the win condition alone.

Live checks matched the server in both layouts. The Marine-first scoreboard on The Lost Fleet showed 1–5. With the player on Strogg in a private Team DM game on Campgrounds Redux, the scoreboard showed Strogg 3 and Marine 5.

## Balance recommendation

1. **Playtest Weapon Stay in 3.2 first.** Preserve normal multiplayer rules and keep the other three Arena Team DM matches as comparisons. Check how long it takes an active player to collect their first non-starting weapon from several spawns. Track failed visits and ammo shortages too. A 10-second respawn made a smaller difference at the tested time.
2. **Treat the early lead as a separate question.** Compare the same routes with and without Voss's qualifier bonus and record deaths by ally, team score at 30, 60 and 90 seconds, and completed matches. If allies still die repeatedly, inspect their routes and whether they re-enter fights alone. Raising the frag limit can lengthen a losing game without giving the player more control.
3. **Keep the duel distinct.** If the qualifier bonus matters in active play, remove it from the 3.2 roster first. Compare 3.3 with fixed starting gear before adjusting it. Preserve the Voss duel and his shared character profile.
4. **Check both ends of the ladder with players.** Verify that Training offers a useful fallback in required team matches. At the top, compare Sledge and Makron with the same player and difficulty. If different settings are meant to feel different even at the skill cap, adjust encounter design or explain the plateau on the match card. Changing global bot aim would affect unrelated modes.

These short samples cannot establish player win rates. Play through all three qualifiers and the boss on each setting before calling the tier balanced. Check that leaving Arena restores the player's multiplayer settings.
