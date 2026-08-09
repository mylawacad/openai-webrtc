# Seed catalogue — resolved deep links

For a 6-year-old and an 8-year-old. Region **en-us**.

Every URL below was pulled from the provider's own site, not from memory. Content filter applied:
**calm pacing, kind characters, no fighting, no screeching, no menacing villains.** Wobbles are
flagged ⚠️ rather than quietly included.

**Verification status:** only `Mickey Mouse Clubhouse` has been launched on the actual TV and
confirmed playing. The rest come from official provider search results — high confidence on the
URL form, unproven on the TV. The launch-and-confirm step in design doc §4.2 is what closes that
gap, one show at a time.

---

## 1. URL formats, as they actually are

| Provider | Form | Notes |
|---|---|---|
| Disney+ | `https://www.disneyplus.com/browse/entity-<uuid>` | The `/series/<slug>/<id>` form is **legacy** and returns error 41 |
| Netflix | `https://www.netflix.com/title/<numeric-id>` | Clean, one id per title |
| Prime Video | `https://www.primevideo.com/detail/<ASIN>` | ⚠️ **per season**, not per series — see §6 |
| Hulu | `https://www.hulu.com/series/<slug>-<uuid>` | ⚠️ most PBS Kids content is Live TV only — see §6 |

---

## 2. Disney+

### Series

| Title | Band | URL |
|---|---|---|
| Bluey | Both | `https://www.disneyplus.com/browse/entity-fa6973b9-e7cf-49fb-81a2-d4908e4bf694` |
| Bluey Minisodes | Both | `https://www.disneyplus.com/browse/entity-b3563311-3e65-42d5-921c-9c9c3a43cb0f` |
| Bluey Compilations | Both | `https://www.disneyplus.com/browse/entity-e878689c-487f-4041-bd45-cc4551f0a2e5` |
| Chip 'n Dale's Rescue Rangers | Both | `https://www.disneyplus.com/browse/entity-e726147e-3ac5-4ecf-b5f4-debf38e9a78a` |
| Mickey Mouse Clubhouse ✅ | 6 | `https://www.disneyplus.com/browse/entity-eb0bb177-6278-48ec-902d-4efb916a7a39` |
| Mickey Mouse Clubhouse+ | 6 | `https://www.disneyplus.com/browse/entity-7c9b2df7-b2da-4a12-9c79-411e92914f0c` |
| Mickey Mouse Funhouse | 6 | `https://www.disneyplus.com/browse/entity-5d98f826-b31c-4661-bd65-90e95e630bdd` |
| Puppy Dog Pals | 6 | `https://www.disneyplus.com/browse/entity-87e268f4-1dc3-4fd3-8e41-41dc246eed02` |
| Doc McStuffins | 6 | `https://www.disneyplus.com/browse/entity-e6d3337a-4efc-4143-97e1-afc505a40a48` |
| Bear in the Big Blue House | 6 | `https://www.disneyplus.com/browse/entity-89d30dcb-5584-434b-b990-beb3ccc0dce4` |
| Alice's Wonderland Bakery | Both | `https://www.disneyplus.com/browse/entity-1d2914e7-7a77-47d4-a9eb-706e78f6ad92` |
| Muppet Babies | Both | `https://www.disneyplus.com/browse/entity-3961b209-f436-4f51-8f99-6b2de6cf39b4` |
| Sofia the First | Both | `https://www.disneyplus.com/browse/entity-bc455c45-a11d-43fe-ac7d-3afdfc264909` |
| Sofia the First: Royal Magic | Both | `https://www.disneyplus.com/browse/entity-6cb79190-540d-480b-bc83-de2045ceadbf` |
| Vampirina | Both | `https://www.disneyplus.com/browse/entity-f8943a45-a9dd-4554-92ba-5c43560ee888` |

✅ = launched and confirmed playing on your bedroom TV.

### Films

| Title | Band | URL |
|---|---|---|
| Winnie the Pooh (2011) | Both | `https://www.disneyplus.com/browse/entity-12f24f7f-e650-4fa2-93ff-50e339c56b22` |
| The Aristocats | Both | `https://www.disneyplus.com/browse/entity-ddf5fd68-acd7-47ae-8632-22aa3b6a4ba8` |
| Luca | Both | `https://www.disneyplus.com/browse/entity-f28b825f-c207-406b-923a-67f85e6d90e0` |
| Christopher Robin | 8 | `https://www.disneyplus.com/browse/entity-e3fe63c9-42ee-4f32-901d-a17d456aba36` |
| Chip 'n Dale: Rescue Rangers (2022) | 8 | ⚠️ live-action/CG reboot, busier than the series — `https://www.disneyplus.com/browse/entity-a44739c7-ab93-43b7-a9bc-e14e094204c3` |

---

## 3. Netflix

| Title | Band | URL |
|---|---|---|
| Gabby's Dollhouse | 6 | `https://www.netflix.com/title/81009946` |
| Gabby's Dollhouse: The Movie | 6 | `https://www.netflix.com/title/82182294` |
| Puffin Rock | 6 | `https://www.netflix.com/title/80044965` |
| Trash Truck | Both | `https://www.netflix.com/title/80234731` |
| A Trash Truck Christmas | Both | `https://www.netflix.com/title/81010807` |
| Ask the StoryBots | Both | `https://www.netflix.com/title/80108159` |
| StoryBots: Answer Time | Both | `https://www.netflix.com/title/81091578` |
| Octonauts | Both | `https://www.netflix.com/title/80020935` |
| Octonauts: Above & Beyond | Both | `https://www.netflix.com/title/81154899` |
| Octonauts & the Great Barrier Reef | Both | `https://www.netflix.com/title/81012822` |
| Shaun the Sheep | Both | `https://www.netflix.com/title/70155567` |
| Shaun the Sheep: Adventures from Mossy Bottom | Both | `https://www.netflix.com/title/81193152` |
| Shaun the Sheep Movie | Both | `https://www.netflix.com/title/80039125` |
| A Shaun the Sheep Movie: Farmageddon | Both | `https://www.netflix.com/title/80242602` |
| The Magic School Bus | Both | `https://www.netflix.com/title/70264612` |
| The Magic School Bus Rides Again | Both | `https://www.netflix.com/title/80108373` |
| Waffles + Mochi | Both | `https://www.netflix.com/title/81035680` |
| Waffles + Mochi's Restaurant | Both | `https://www.netflix.com/title/81609457` |
| Green Eggs and Ham | Both | `https://www.netflix.com/title/80057250` |
| Ada Twist, Scientist | Both | `https://www.netflix.com/title/80198673` |
| Chip and Potato | 6 | `https://www.netflix.com/title/80213643` |
| Hilda | 8 | ⚠️ occasional eerie moments — `https://www.netflix.com/title/80115346` |
| Hilda and the Mountain King | 8 | ⚠️ as above — `https://www.netflix.com/title/81150180` |

---

## 4. Prime Video

⚠️ **Every entry is one season.** Prime has no series-level deep link; each season is a separate
ASIN. See §6.

| Title | Season | URL |
|---|---|---|
| Tumble Leaf | 1 | `https://www.primevideo.com/detail/0QSRG0AVZB88E1CTXU737QPM7N` |
| Tumble Leaf | 2 | `https://www.primevideo.com/detail/0PHVGQZIXXBW3I7VGMZGUJT79K` |
| Tumble Leaf | 3 | `https://www.primevideo.com/detail/0FFKV165JZI2X1N3Z4BB9XUM1C` |
| Tumble Leaf | 4 | `https://www.primevideo.com/detail/0I9X1774EN5HF0N15GQZKN3BOI` |
| Pete the Cat | 101 | `https://www.primevideo.com/detail/0TVNLRJYW8KQVILEXQWJUHOCAP` |
| The Stinky & Dirty Show | 1 | `https://www.primevideo.com/detail/0U44E08N4F3GMFVIDRHREE3UU7` |
| The Stinky & Dirty Show | 2 | `https://www.primevideo.com/detail/0SC86C271H8VIGPAHDQ8WC0IU4` |

---

## 5. Hulu

| Title | Band | URL |
|---|---|---|
| Curious George | 6 | `https://www.hulu.com/series/curious-george-29a4727e-6ac4-4b99-9e91-08c8d872c733` |
| Jorge el Curioso (Spanish) | 6 | `https://www.hulu.com/series/jorge-el-curioso-104c7ad0-2697-4278-9970-b4daa31104b0` |
| Oddbods | Both | `https://www.hulu.com/series/oddbods-08833ac4-a22c-441a-9fc2-b6d9ce9ef34e` |

Thin, and §6 explains why.

---

## 6. Problems found while resolving

### Prime Video has no series-level link

Tumble Leaf returned four separate ASINs, one per season; Pete the Cat returned nine. There is no
single "the show" URL. Consequences for the design:

- `show_t.url` can't hold one link for a Prime title. Either store season 1 and accept it, or the
  struct needs a small array.
- The 8-year-old asking for "Tumble Leaf" gets season 1 every time unless something tracks progress.
- Worth testing on the TV: whether launching a season ASIN lands somewhere sensible, or dumps you
  at an unhelpful season page.

### Hulu's PBS Kids content is Live TV, not on demand

This kills most of what I originally listed for Hulu. **Daniel Tiger's Neighborhood, Molly of
Denali, Odd Squad, Elinor Wonders Why, Nature Cat, Arthur, Wild Kratts** — none resolve to a
`hulu.com/series/…` page. Hulu's own press release describes PBS Kids as an addition to the **Live
TV channel lineup**, and Wild Kratts only produced `hulu.com/wild-kratts`, a Live-TV landing page.

A live channel can't be deep-linked to a specific show, so these are out unless you have Hulu +
Live TV *and* accept whatever is airing. My earlier Hulu column was largely wrong, and this is why.

### Disney+ has duplicate entity IDs

Several titles returned more than one entity UUID — Mickey Mouse Funhouse gave two, Doc McStuffins
gave several across its spin-offs. I picked the one whose title matched exactly. Some may be
regional or shorts variants, which is another argument for proving each on the TV before saving.

---

## 7. Still unresolved

Not padding the list with guesses:

- **Paw Patrol** — you asked for it specifically, but it isn't on any of your four in the US
  (Paramount+). It's also the most tension-driven title discussed here.
- **Daniel Tiger, Molly of Denali, Odd Squad, Elinor Wonders Why, Nature Cat, Arthur, Wild Kratts** —
  Hulu Live TV only (see §6). These were the calmest titles on the original list, so it's a real loss.
- **Firebuds, Eureka!, T.O.T.S., Little Einsteins, Handy Manny, Fancy Nancy, Me & Mickey** —
  Disney+, not yet looked up. Straightforward to resolve, I just stopped to report the format
  problems first.
- **Creative Galaxy, Wishenpoof, If You Give a Mouse a Cookie, Do Re & Mi, The Bug Diaries** —
  Prime, and they'll all hit the per-season issue.

---

## 8. Seed array

```c
typedef struct { const char *name; uint8_t app; const char *url; } seed_entry_t;

static const seed_entry_t g_seed[] = {
  /* --- Disney+ --- */
  { "Bluey",                       TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-fa6973b9-e7cf-49fb-81a2-d4908e4bf694" },
  { "Chip 'n Dale's Rescue Rangers",TV_APP_DISNEY, "https://www.disneyplus.com/browse/entity-e726147e-3ac5-4ecf-b5f4-debf38e9a78a" },
  { "Mickey Mouse Clubhouse",      TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-eb0bb177-6278-48ec-902d-4efb916a7a39" },
  { "Mickey Mouse Funhouse",       TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-5d98f826-b31c-4661-bd65-90e95e630bdd" },
  { "Puppy Dog Pals",              TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-87e268f4-1dc3-4fd3-8e41-41dc246eed02" },
  { "Doc McStuffins",              TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-e6d3337a-4efc-4143-97e1-afc505a40a48" },
  { "Bear in the Big Blue House",  TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-89d30dcb-5584-434b-b990-beb3ccc0dce4" },
  { "Alice's Wonderland Bakery",   TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-1d2914e7-7a77-47d4-a9eb-706e78f6ad92" },
  { "Muppet Babies",               TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-3961b209-f436-4f51-8f99-6b2de6cf39b4" },
  { "Sofia the First",             TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-bc455c45-a11d-43fe-ac7d-3afdfc264909" },
  { "Vampirina",                   TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-f8943a45-a9dd-4554-92ba-5c43560ee888" },
  { "Winnie the Pooh",             TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-12f24f7f-e650-4fa2-93ff-50e339c56b22" },
  { "The Aristocats",              TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-ddf5fd68-acd7-47ae-8632-22aa3b6a4ba8" },
  { "Luca",                        TV_APP_DISNEY,  "https://www.disneyplus.com/browse/entity-f28b825f-c207-406b-923a-67f85e6d90e0" },

  /* --- Netflix --- */
  { "Gabby's Dollhouse",           TV_APP_NETFLIX, "https://www.netflix.com/title/81009946" },
  { "Puffin Rock",                 TV_APP_NETFLIX, "https://www.netflix.com/title/80044965" },
  { "Trash Truck",                 TV_APP_NETFLIX, "https://www.netflix.com/title/80234731" },
  { "Ask the StoryBots",           TV_APP_NETFLIX, "https://www.netflix.com/title/80108159" },
  { "StoryBots Answer Time",       TV_APP_NETFLIX, "https://www.netflix.com/title/81091578" },
  { "Octonauts",                   TV_APP_NETFLIX, "https://www.netflix.com/title/80020935" },
  { "Octonauts Above and Beyond",  TV_APP_NETFLIX, "https://www.netflix.com/title/81154899" },
  { "Shaun the Sheep",             TV_APP_NETFLIX, "https://www.netflix.com/title/70155567" },
  { "The Magic School Bus",        TV_APP_NETFLIX, "https://www.netflix.com/title/70264612" },
  { "The Magic School Bus Rides Again", TV_APP_NETFLIX, "https://www.netflix.com/title/80108373" },
  { "Waffles and Mochi",           TV_APP_NETFLIX, "https://www.netflix.com/title/81035680" },
  { "Green Eggs and Ham",          TV_APP_NETFLIX, "https://www.netflix.com/title/80057250" },
  { "Ada Twist Scientist",         TV_APP_NETFLIX, "https://www.netflix.com/title/80198673" },
  { "Chip and Potato",             TV_APP_NETFLIX, "https://www.netflix.com/title/80213643" },
  { "Hilda",                       TV_APP_NETFLIX, "https://www.netflix.com/title/80115346" },

  /* --- Prime Video (season 1 only; see §6) --- */
  { "Tumble Leaf",                 TV_APP_PRIME,   "https://www.primevideo.com/detail/0QSRG0AVZB88E1CTXU737QPM7N" },
  { "Pete the Cat",                TV_APP_PRIME,   "https://www.primevideo.com/detail/0TVNLRJYW8KQVILEXQWJUHOCAP" },
  { "The Stinky and Dirty Show",   TV_APP_PRIME,   "https://www.primevideo.com/detail/0U44E08N4F3GMFVIDRHREE3UU7" },

  /* --- Hulu --- */
  { "Curious George",              TV_APP_HULU,    "https://www.hulu.com/series/curious-george-29a4727e-6ac4-4b99-9e91-08c8d872c733" },
  { "Oddbods",                     TV_APP_HULU,    "https://www.hulu.com/series/oddbods-08833ac4-a22c-441a-9fc2-b6d9ce9ef34e" },
};
```

## 9. Deliberately excluded

Recorded so nobody adds them back by reflex — all fail the no-fighting / no-screeching test:
Spidey and His Amazing Friends, PJ Masks, Teen Titans Go!, Ninjago, Transformers, Pokémon, Power
Rangers, Miraculous Ladybug, The Lion Guard, Kung Fu Panda, Camp Cretaceous, Big Hero 6: The
Series, all Marvel and Star Wars. Cocomelon excluded for the frantic edit and the age band, not
for content.
