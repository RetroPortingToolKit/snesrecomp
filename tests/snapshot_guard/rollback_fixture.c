/* Inserted after the production RtlRollbackResidue type and before the
 * production rollback save/load bodies. The real capture/apply reach host
 * clocks, the APU scheduler and the interpreter bridge; these stand-ins carry
 * one host value (the frame counter) and count applications, so a test can
 * see whether a rollback load applied its residue. */
static unsigned residue_applies;
static void rtl_rb_residue_capture(RtlRollbackResidue *r) {
    memset(r, 0, sizeof(*r));
    r->magic = RTL_RB_RESIDUE_MAGIC;
    r->version = RTL_RB_RESIDUE_VERSION;
    r->frame_counter = snes_frame_counter;
}
static void rtl_rb_residue_apply(const RtlRollbackResidue *r) {
    snes_frame_counter = r->frame_counter;
    ++residue_applies;
}
