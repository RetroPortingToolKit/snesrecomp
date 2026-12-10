/* Included once at the end of superfx_starfox_aux_timing.inc. Whole retail
 * D198..D470 creator, D198 prefetched through AD88 prefetched. The producer
 * supplies original ordered pool-slot decisions, not host time or opcode
 * counts. Each phase below is a complete source operation; no ISA is read,
 * decoded, executed or retained to determine the logical deadline. */

static bool particle_create_dispatch(SuperFxSemanticTiming *t, uint8_t kind) {
  static const uint16_t bodies[7] = {
    0xd3fd, 0xd387, 0xd316, 0xd2a6, 0xd3f9, 0xd234, 0xd401
  };
  /* Seven authored kind tests, each with a seven-byte nonmatching phase
   * and an eleven-byte matching long branch. This is semantic type dispatch,
   * not a walk of guest instructions. Each target enters prefetched. */
  for (uint8_t tested = 1; tested <= kind; ++tested) {
    const uint16_t at = (uint16_t)(0xd1d6u + 11u * (tested - 1u));
    if (!fetch_span(t, (uint16_t)(at + 1u), 6)) return false;
    if (tested == kind)
      return fetch_span(t, (uint16_t)(at + 7u), 4) &&
          fetch_span(t, bodies[kind - 1u], 1);
    if (!fetch_span(t, (uint16_t)(at + 11u), 1)) return false;
  }
  return false;
}

static bool particle_create_table(SuperFxSemanticTiming *t, uint8_t kind,
                                  const SuperFxStarFoxParticleSpawn *slot) {
  const uint16_t entry = kind == 6 ? 0xd234 : kind == 4 ? 0xd2a6 : 0xd401;
  const uint16_t remainder = kind == 6 ? 65u : 63u;
  const uint16_t odd = (uint16_t)(entry + 0x24u + remainder);
  const uint16_t colour = (uint16_t)(odd + 2u);
  /* LIFE/FLAGS and the table-address operation. Both initial byte stores
   * are separated from any later publication by at least nine fetches. */
  if (!fetch_span(t, (uint16_t)(entry + 1u), 32)) return false;
  t->rom_wait = bus_cost(t);
  /* The first GETBS follows two cached code fetches after its R14 write.
   * Those code lines are filled BEFORE issuing R14. Thus a warm caller pays
   * d-2h here; type7 is outside CBRD1B0's window, and its uncached code fetch
   * synchronizes the complete request instead. fetch_span handles both. */
  if (!fetch_span(t, (uint16_t)(entry + 0x21u), 2) ||
      !advance(t, t->rom_wait) ||
      !fetch_span(t, (uint16_t)(entry + 0x23u), 1)) return false;
  t->rom_wait = bus_cost(t); /* Original INC14 issues the second table byte. */
  /* Actual VX/X, VY/Y, VZ/Z production, including the selected PRNG update
   * and type6 DIV2 operations. Three position words each serialize their
   * low/high byte by d. No later dependent RAM access occurs in this phase;
   * every other publication is separated by enough code to retire its wait.
   * The second GETBS is at least eleven fetches after its request, so no
   * additional data-read wait survives (type7 synchronizes at its first
   * uncached fetch). Final colour publication is modeled separately. */
  if (!fetch_span(t, (uint16_t)(entry + 0x24u), remainder) ||
      !advance(t, 3u * bus_cost(t)) ||
      (slot->odd_slot && !fetch_span(t, odd, 2)) ||
      !fetch_span(t, colour, 8)) return false;
  t->ram_wait = bus_cost(t); /* Colour byte, with the next long jump prefetched. */
  return fetch_span(t, (uint16_t)(colour + 8u), 3) &&
      fetch_span(t, 0xd223, 1);
}

static bool particle_create_fire(SuperFxSemanticTiming *t, uint8_t kind,
                                 const SuperFxStarFoxParticleSpawn *slot) {
  const bool up = kind == 2;
  /* The complete fire producer has byte publications only. Its FLAGS,
   * VX, VY, VZ and colour writes are each separated from the following RAM
   * observation/publication by at least ten code fetches. Their waits
   * therefore overlap code completely; the final colour byte remains live
   * until the following jump/count/return code retires it. Source PRNG is
   * integer arithmetic, with no hidden multiply or ROM-table operation. */
  if (!fetch_span(t, up ? 0xd388 : 0xd317, up ? 33u : 32u) ||
      (slot->x_negative && !fetch_span(t, up ? 0xd3a9 : 0xd337, 2)) ||
      !fetch_span(t, up ? 0xd3ab : 0xd339, 47) ||
      (slot->z_negative && !fetch_span(t, up ? 0xd3da : 0xd368, 2)) ||
      !fetch_span(t, up ? 0xd3dc : 0xd36a, 15) ||
      (slot->colour_zero && !fetch_span(t, up ? 0xd3eb : 0xd379, 2)) ||
      !fetch_span(t, up ? 0xd3ed : 0xd37b, 9)) return false;
  t->ram_wait = bus_cost(t);
  return fetch_span(t, up ? 0xd3f6 : 0xd384, 3) && fetch_span(t, 0xd223, 1);
}

bool superfx_starfox_aux_timing_particle_create(SuperFxSemanticTiming *t,
    uint8_t kind, const SuperFxStarFoxParticleSpawn *slots, uint16_t count) {
  if (!t || !t->valid || t->pbr != 1 || kind < 1u || kind > 7u ||
      !slots || !count || count > 300u) return false;
  /* LOOP begins at300 and advances only after the selected slot operation.
   * A count-limited return happens before that pointer/LOOP phase. A shorter
   * event list without such a return would omit actual work, not prove it. */
  for (uint16_t i = 0; i < count; ++i) {
    const SuperFxStarFoxParticleSpawn *s = &slots[i];
    if (s->odd_slot != (((300u - i) & 1u) != 0) ||
        (s->count_done && (s->occupied || i + 1u != count))) return false;
  }
  if (count < 300u && !slots[count - 1u].count_done) return false;
  /* Save the caller, select data bank14 and initialize the actual pool,
   * random word and300-slot limit. CACHE D1B1 prefetches D1B2 and therefore
   * selects CBRD1B0; an already matching window keeps its valid lines. */
  if (!fetch_span(t, 0xd199, 2) || !publish_word(t) ||
      !fetch_span(t, 0xd19b, 14) || !advance(t, t->rom_wait)) return false;
  t->rombr = 0x14;
  if (!fetch_span(t, 0xd1a9, 6) || !advance(t, t->ram_wait) ||
      !fetch_span(t, 0xd1af, 4)) return false;
  rebase_cache(t, 0xd1b0);
  if (!fetch_span(t, 0xd1b3, 2)) return false;
  const uint32_t d = bus_cost(t), h = cache_cost(t);
  for (uint16_t i = 0; i < count; ++i) {
    const SuperFxStarFoxParticleSpawn *s = &slots[i];
    if (!fetch_span(t, 0xd1b5, 2) || !advance(t, t->ram_wait) ||
        !fetch_span(t, 0xd1b7, 3) ||
        !fetch_span(t, s->occupied ? 0xd227 : 0xd1ba, 1)) return false;
    if (!s->occupied) {
      /* Zero XYZ, publish UNIQUE and LIFE. Four position/identity word
       * stores serialize by d; successive words are six fetches apart.
       * Only UNIQUE-high to LIFE-byte has a shorter three-fetch gap. D1D0
       * is necessarily filled before UNIQUE, so its exact extra is d-3h
       * when positive. LIFE finishes with the first type test prefetched. */
      if (!fetch_span(t, 0xd1bb, 28) ||
          !advance(t, 4u * d + (d > 3u * h ? d - 3u * h : 0u))) return false;
      t->ram_wait = d;
      if (!particle_create_dispatch(t, kind)) return false;
      bool ok;
      if (kind == 1 || kind == 5) {
        /* Retail compiles these generators out. Their complete bodies are
         * only IWT15,D223/NOP; no flags or velocity initialization occurs. */
        ok = fetch_span(t, kind == 1 ? 0xd3fe : 0xd3fa, 3) &&
             fetch_span(t, 0xd223, 1);
      } else if (kind == 2 || kind == 3) {
        ok = particle_create_fire(t, kind, s);
      } else {
        ok = particle_create_table(t, kind, s);
      }
      if (!ok || !fetch_span(t, 0xd224, 3) ||
          !fetch_span(t, s->count_done ? 0xd22c : 0xd227, 1)) return false;
      if (s->count_done) break;
    }
    if (!fetch_span(t, 0xd228, 4) ||
        !fetch_span(t, i + 1u == count ? 0xd22c : 0xd1b4, 1)) return false;
  }
  /* Persist the final PRNG word, pop the actual caller and prefetch AD88.
   * The immediate word serialization and its remaining high-byte request
   * are composed through the real four-fetch gap before the stack read. */
  return fetch_span(t, 0xd22d, 3) && publish_word(t) &&
      fetch_span(t, 0xd230, 4) && advance(t, t->ram_wait) &&
      fetch_span(t, 0xad88, 1);
}
