"""Reviewed differences (mod_group.h snes_mod_group_set_reviewed): how a title
built from other content than the original offers features written for the
original. Same real engine files and program as test_mod_groups.py, with the
image changed BEFORE the machine loads it, as a title's content build does.

  * nothing is accepted without a table, or with a table for another image;
  * a group is on only when every byte it depends on is the original's or
    holds the bytes reviewed for that group and that kind of check;
  * one flipped byte, or one entry left out, turns off that group only;
  * a hook or operand site on reviewed guard bytes stays refused for everyone
    else, and an operand site must keep its opcode whatever was reviewed;
  * an entry covers its own span only: not a longer range, not a shorter
    guard, not another group's bytes under an overlapping entry;
  * differences that are not bytes (an exact image size) are never accepted;
  * the original image needs, accepts and reports nothing.
"""
import re

from test_mod_groups import _MAIN, run_group_program

_BODY = r'''
static void edit_content(uint8 *at) {
  at[0x0105] = 0x03;     /* hook A's own instruction: F0 02 -> F0 03 */
  at[0x0505] = 0x11;     /* RoutineX */
  at[0x0506] = 0x12;
  at[0x0703] = 0x99;     /* the data table */
  at[0x0A02] = 0x42;     /* code no certified routine covers */
  at[0x0301] = 0x35;     /* operand site: LDA #$1234 -> #$1235 */
  at[0x0901] = 0x77;     /* RoutineM, which also needs an exact image size */
}
static uint8 content[0x8000];
static SnesModReviewed table[16];
static unsigned table_count;
static void add(const char *group, SnesModReviewedKind kind, uint32_t pc, uint32_t length) {
  SnesModReviewed *e = &table[table_count++];
  *e = (SnesModReviewed){ .group = group, .kind = kind, .pc24 = pc, .length = length, .note = "test" };
  sha256_compute(content + (pc & 0x7FFF), length, e->sha256);
}
static int find_entry(const char *group, SnesModReviewedKind kind) {
  for (unsigned i = 0; i < table_count; ++i)
    if (!strcmp(table[i].group, group) && table[i].kind == kind) return (int)i;
  assert(0); return -1;
}
/* The table without entry `skip` (-1: whole). */
static void declare(int skip, const uint8_t digest[32]) {
  SnesModReviewed some[16]; unsigned n = 0;
  for (unsigned i = 0; i < table_count; ++i) if ((int)i != skip) some[n++] = table[i];
  assert(snes_mod_group_set_reviewed(digest, some, n));
}
enum { HOOKED, ASSUMES, READS, RANGE, OTHER, SIZED, PLAIN, SETS, SETS_OTHER, GROUPS };
static int id[GROUPS];
static Feature seen[GROUPS];
static unsigned live_mask(void) {
  unsigned m = 0;
  for (unsigned i = 0; i < GROUPS; ++i) m |= (unsigned)snes_mod_group_live(id[i]) << i;
  return m;
}
static unsigned reviewed_of(unsigned i) {
  SnesModGroupInfo info; assert(snes_mod_group_info((unsigned)id[i], &info)); return info.reviewed;
}
static bool why(unsigned i, const char *text) { return strstr(snes_mod_group_reason(id[i]), text) != NULL; }

int main(int argc, char **argv) {
  const bool original = argc > 1 && !strcmp(argv[1], "original");
  k_rom = ROM;
  memcpy(content, ROM, sizeof content);
  for (unsigned i = 0; i < 8; ++i)
    sha256_compute(content + k_spans[i].offset, k_spans[i].length, k_spans[i].sha256);
  sha256_compute(content, sizeof content, k_sources.image_sha256);
  static const unsigned rel[] = {0x1c, 0x0a, 0x0e, 0x1a, 0x1e};
  for (unsigned i = 0; i < 5; ++i) {
    unsigned pc = content[0x7fe0 + rel[i]] | content[0x7fe0 + rel[i] + 1] << 8;
    k_facts.vectors[i] = (uint16_t)(pc == 0xffff ? 0 : pc);
  }
  const bool opcode = argc > 1 && !strcmp(argv[1], "opcode");
  if (!original) edit_content(content);
  if (opcode) content[0x0300] = 0xC9;   /* the site is a CMP now */
  memcpy(image, content, sizeof image);
  uint8_t digest[32], other[32];
  sha256_compute(content, sizeof content, digest);
  sha256_compute(content, 1, other);
  assert(snes_program_sources_register(&k_sources));
  Cart cart = {0}; cart.type = CART_LOROM; cart.rom = image; cart.romSize = cart.romImageSize = sizeof image;
  Snes machine = {0}; machine.cart = &cart; g_snes = &machine;
  snes_mod_group_set_reference_loader(load_reference, k_sources.image_sha256);
  assert(snes_image_edit_add_observer(revalidate));

  const SnesModReviewedKind CODE = SNES_MOD_REVIEWED_CODE, DATA = SNES_MOD_REVIEWED_DATA,
                            GUARD = SNES_MOD_REVIEWED_GUARD;
  add("hooked", GUARD, 0x008104, 2);          /* bank bit 7 does not matter */
  add("hooked", CODE, 0x808104, 2);
  add("assumes", CODE, 0x808505, 2);
  add("reads", DATA, 0x808700, 8);
  add("range", CODE, 0x808A02, 1);
  add("sized", CODE, 0x808900, 8);
  add("other", DATA, 0x808104, 2);            /* right bytes, wrong kind */

  add("sets", GUARD, 0x008300, 3);
  add("sets", CODE, 0x808300, 3);
  add("sets-other", CODE, 0x808300, 3);       /* no GUARD of its own */
  add("assumes", SNES_MOD_REVIEWED_ADDED, 0x808B00, 4);   /* what the reviewed code runs */

  static const uint32_t op_c[] = { 0x008300 };
  static const uint16_t value_c[] = { 7 };
  static const uint32_t hook_a[] = { 0x008104 }, hook_b[] = { 0x008200 }, hook_u[] = { 0x008A10 };
  static const uint32_t routine_x[] = { 0x008500 }, routine_m[] = { 0x008900 };
  static const SnesModDataRange data[] = { { 0x008700, 8 } }, code_u[] = { { 0x008A00, 0x20 } };
  const SnesModGroupDecl decl[GROUPS] = {
    [HOOKED]  = { .name = "hooked", .hooks = hook_a, .hook_count = 1, .summary = "on hook A" },
    [ASSUMES] = { .name = "assumes", .routines = routine_x, .routine_count = 1 },
    [READS]   = { .name = "reads", .data = data, .data_count = 1 },
    [RANGE]   = { .name = "range", .hooks = hook_u, .hook_count = 1, .code = code_u, .code_count = 1 },
    [OTHER]   = { .name = "other", .hooks = hook_a, .hook_count = 1 },
    [SIZED]   = { .name = "sized", .routines = routine_m, .routine_count = 1 },
    [PLAIN]   = { .name = "plain", .hooks = hook_b, .hook_count = 1 },
    [SETS]    = { .name = "sets", .operands = op_c, .values = value_c, .operand_count = 1 },
    [SETS_OTHER] = { .name = "sets-other", .operands = op_c, .values = value_c, .operand_count = 1 },
  };
  assert(snes_program_sources_loaded_image_is(digest) == -1);
  assert(snes_program_sources_apply(&k_main, image, sizeof image, "loaded"));
  assert(snes_program_sources_loaded_image_is(digest) == 1 && snes_program_sources_loaded_image_is(other) == 0);
  for (unsigned i = 0; i < GROUPS; ++i) {
    SnesModGroupDecl d = decl[i]; d.on_change = changed; d.context = &seen[i];
    id[i] = snes_mod_group_request(&d);
    assert(id[i] >= 0);
  }
  if (original) {
    /* Everything holds by itself; a table changes nothing, whatever it says.
     * (RoutineM's exact size does not hold here either: the program expects
     * another one, so that group is off with or without a table.) */
    unsigned all = (1u << GROUPS) - 1 & ~(1u << SIZED);
    assert(live_mask() == all && reference_loads == 0);
    snes_mod_group_report(stdout);
    declare(-1, digest);
    assert(live_mask() == all);
    /* (An ADDED entry asks for its bytes on any image the table names.) */
    for (unsigned i = 0; i < GROUPS; ++i) assert(reviewed_of(i) == (i == ASSUMES));
    puts("ok");
    return 0;
  }

  uint16 v = 0;
  if (opcode) {
    /* Reviewed or not, a value for LDA's immediate is none for CMP's. */
    declare(-1, digest);
    assert(!snes_mod_group_live(id[SETS]) && why(SETS, "operand $008300 cannot go live"));
    assert(snes_mod_group_live(id[HOOKED]) && !snes_mod_operand_get(0x008300, &v));
    puts("ok");
    return 0;
  }
  const unsigned plain = 1u << PLAIN;
  const unsigned full = 1u << HOOKED | 1u << ASSUMES | 1u << READS | 1u << RANGE | 1u << SETS | plain;
  /* No table: every difference counts. */
  assert(live_mask() == plain);
  assert(why(HOOKED, "hook $008104 cannot go live") && !snes_mod_hook_is_armed(0x008104));
  assert(why(READS, "ROM data $008700+8 read by this feature differs from the original"));
  assert(!why(READS, "reviewed"));
  assert(why(SETS, "operand $008300 cannot go live") && !snes_mod_operand_get(0x008300, &v));
  /* A table for another image accepts nothing and changes no reason. */
  declare(-1, other);
  assert(live_mask() == plain && !why(READS, "reviewed"));
  revalidate("again");
  assert(live_mask() == plain);

  /* The table for this image. */
  declare(-1, digest);
  assert(live_mask() == full && snes_mod_hook_is_armed(0x008104));
  assert(reviewed_of(HOOKED) == 2 && reviewed_of(ASSUMES) == 2 && reviewed_of(READS) == 1 &&
         reviewed_of(RANGE) == 1 && reviewed_of(PLAIN) == 0);
  /* The hook is live for the reviewed group; the other one sharing it is not
   * on, and says why. */
  assert(why(OTHER, "hook $008104 cannot go live"));
  /* The operand site likewise: in effect for the group that reviewed it. */
  assert(reviewed_of(SETS) == 2 && snes_mod_operand_get(0x808300, &v) && v == 7);
  assert(why(SETS_OTHER, "operand $008300 cannot go live"));
  /* An exact image size is no difference in bytes: never accepted. */
  assert(why(SIZED, "RoutineM: exact image size changed"));
  assert(snes_mod_group_reviewed_used(0) && snes_mod_group_reviewed_used(1) && !snes_mod_group_reviewed_used(6));
  puts("full table:");
  snes_mod_group_report(stdout);

  /* One flipped byte inside a reviewed difference: that group only, until
   * the byte is back. A mod may make that edit; only the feature goes off. */
  static const struct { unsigned group; uint32 at; const char *reason; } flips[] = {
    { HOOKED, 0x0105, "hook $008104 cannot go live" },
    { ASSUMES, 0x0505, "the reviewed bytes at $808505 changed" },
    { ASSUMES, 0x0B03, "the content's code $808B00+4, reviewed for this feature, changed" },
    { READS, 0x0703, "the reviewed bytes at $808703 changed" },
    { RANGE, 0x0A02, "the reviewed bytes at $808A02 changed" },
    { SETS, 0x0302, "operand $008300 cannot go live" },
  };
  for (unsigned i = 0; i < sizeof flips / sizeof flips[0]; ++i) {
    poke(flips[i].at, (uint8)(content[flips[i].at] ^ 0x40));
    assert(live_mask() == (full & ~(1u << flips[i].group)));
    assert(why(flips[i].group, flips[i].reason));
    assert(snes_mod_operand_get(0x008300, &v) == (flips[i].group != SETS));
    poke(flips[i].at, content[flips[i].at]);
    assert(live_mask() == full);
  }
  /* The operand's original bytes: in effect for both groups, unreviewed. */
  poke(0x0301, 0x34);
  assert(live_mask() == (full | 1u << SETS_OTHER) && reviewed_of(SETS) == 0 && snes_mod_operand_get(0x008300, &v));
  poke(0x0301, 0x35);
  assert(live_mask() == full && reviewed_of(SETS) == 2 && snes_mod_operand_get(0x008300, &v) && v == 7);
  /* A difference next to a reviewed one. */
  poke(0x0504, 0x66);
  assert(live_mask() == (full & ~(1u << ASSUMES)) && why(ASSUMES, "$808504 is not a reviewed difference"));
  poke(0x0504, content[0x0504]);
  /* The original's bytes again: on without the review; then the reviewed
   * bytes again: the hook moves to its reviewed hold and stays live. */
  poke(0x0105, 0x02);
  assert(live_mask() == (full | 1u << OTHER) && reviewed_of(HOOKED) == 0 && !snes_mod_group_reviewed_used(0));
  puts("original hook bytes:");
  snes_mod_group_report(stdout);
  poke(0x0105, 0x03);
  assert(live_mask() == full && snes_mod_hook_is_armed(0x008104) && reviewed_of(HOOKED) == 2);

  /* One entry left out: that group only. */
  static const struct { unsigned group; const char *name; int kind; const char *reason; } gone[] = {
    { HOOKED, "hooked", SNES_MOD_REVIEWED_GUARD, "hook $008104 cannot go live" },
    { HOOKED, "hooked", SNES_MOD_REVIEWED_CODE, "$808105 is not a reviewed difference" },
    { ASSUMES, "assumes", SNES_MOD_REVIEWED_CODE, "$808505 is not a reviewed difference" },
    { READS, "reads", SNES_MOD_REVIEWED_DATA, "$808703 is not a reviewed difference" },
    { RANGE, "range", SNES_MOD_REVIEWED_CODE, "$808A02 is not a reviewed difference" },
    { SETS, "sets", SNES_MOD_REVIEWED_GUARD, "operand $008300 cannot go live" },
    { SETS, "sets", SNES_MOD_REVIEWED_CODE, "$808301 is not a reviewed difference" },
  };
  for (unsigned i = 0; i < sizeof gone / sizeof gone[0]; ++i) {
    declare(find_entry(gone[i].name, (SnesModReviewedKind)gone[i].kind), digest);
    assert(live_mask() == (full & ~(1u << gone[i].group)) && why(gone[i].group, gone[i].reason));
  }
  /* An entry is worth its own span: a neighbouring part of the difference, a
   * part of the guard, or a longer span with a byte nobody reviewed is not. */
  {
    SnesModReviewed keep = table[find_entry("assumes", CODE)], *e = &table[find_entry("assumes", CODE)];
    e->length = 1; sha256_compute(content + 0x0505, 1, e->sha256);
    declare(-1, digest);
    assert(!snes_mod_group_live(id[ASSUMES]) && why(ASSUMES, "$808506 is not a reviewed difference"));
    *e = keep;
    e = &table[find_entry("sets", GUARD)]; keep = *e;
    e->length = 2; sha256_compute(content + 0x0300, 2, e->sha256);
    declare(-1, digest);
    assert(!snes_mod_group_live(id[SETS]) && !snes_mod_operand_get(0x008300, &v));
    *e = keep;
    /* Overlapping entries: the wide one stops with any byte of its span; the
     * narrow one still speaks for its own byte, and for that byte only. */
    add("reads", DATA, 0x808702, 2);
    declare(-1, digest);
    assert(live_mask() == full);
    poke(0x0706, 0x55);
    assert(!snes_mod_group_live(id[READS]) && why(READS, "the reviewed bytes at $808706 changed"));
    poke(0x0706, content[0x0706]);
    assert(live_mask() == full);
    --table_count;
  }
  assert(snes_mod_group_set_reviewed(NULL, NULL, 0) && live_mask() == plain && !snes_mod_hook_is_armed(0x008104));

  /* A direct arm, or a plain hold, never goes live on reviewed bytes. */
  declare(-1, digest);
  snes_mod_group_withdraw(id[HOOKED]);
  assert(!snes_mod_hook_is_armed(0x008104));
  assert(snes_mod_hook_arm(0x008104, true) && !snes_mod_hook_is_armed(0x008104) && snes_mod_hook_refusal(0x008104));
  assert(snes_mod_hook_arm(0x008104, false));
  snes_mod_group_withdraw(id[SETS]);
  assert(!snes_mod_operand_get(0x008300, &v));
  assert(snes_mod_operand_set(0x008300, 9) && !snes_mod_operand_get(0x008300, &v) && snes_mod_operand_refusal(0x008300));
  assert(snes_mod_operand_hold(0x008300, 9, true) && !snes_mod_operand_get(0x008300, &v));
  assert(snes_mod_operand_hold(0x008300, 9, false));
  snes_mod_operand_clear(0x008300);
  /* Malformed: refused as a whole. */
  SnesModReviewed bad = table[0]; bad.length = 5;
  assert(!snes_mod_group_set_reviewed(digest, &bad, 1) && !snes_mod_group_live(id[READS]));
  snes_mod_group_reset();
  puts("ok");
  return 0;
}
'''


def _source():
    head, _ = _MAIN.split('int main(void) {', 1)
    # RoutineM also requires an exact image size the image does not have.
    row = '{ 0x808900u, 6, 1, 0, 0, 0, 0, 7, 1, UINT32_MAX,'
    assert head.count(row) == 1
    head = head.replace(row, row.replace('UINT32_MAX', '0x9000u'))
    # run_group_program puts the generated tables before `int main(void) {`.
    return head + _BODY.replace('int main(int argc, char **argv) {',
                                'static int run(int argc, char **argv);\nint main(void) {\n'
                                '  char *args[] = {(char *)"x", getenv("REVIEW_CASE"), NULL};\n'
                                '  return run(args[1] ? 2 : 1, args);\n}\n'
                                'static int run(int argc, char **argv) {')


def test_reviewed_differences(tmp_path, monkeypatch):
    source = _source().replace('#include <string.h>', '#include <string.h>\n#include <stdlib.h>', 1)
    run = run_group_program(tmp_path, source)
    assert run.returncode == 0, run.stdout + run.stderr
    assert run.stdout.strip().endswith('ok'), run.stdout
    on = run.stdout.split('full table:\n', 1)[1].splitlines()[1]
    assert 'hooked (on hook A; 2 reviewed differences)' in on, on
    assert 'reads (1 reviewed difference)' in on and re.search(r'plain(;|$)', on), on
    assert 'is not needed' not in run.stdout.split('original hook bytes:')[0]
    drift = run.stdout.split('original hook bytes:\n', 1)[1]
    assert '[mods] reviewed difference $008104+2 of hooked is not needed (stale entry)' in drift, drift
    assert run.stderr.count('for another image than the one loaded') == 1, run.stderr
    assert 'reviewed difference 0 is malformed' in run.stderr

    monkeypatch.setenv('REVIEW_CASE', 'opcode')
    changed = tmp_path / 'opcode'
    changed.mkdir()
    run = run_group_program(changed, source)
    assert run.returncode == 0, run.stdout + run.stderr

    monkeypatch.setenv('REVIEW_CASE', 'original')
    stock = tmp_path / 'stock'
    stock.mkdir()
    run = run_group_program(stock, source)
    assert run.returncode == 0, run.stdout + run.stderr
    assert 'reviewed' not in run.stdout, run.stdout
