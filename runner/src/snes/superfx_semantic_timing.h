#ifndef SNESRECOMP_SUPERFX_SEMANTIC_TIMING_H
#define SNESRECOMP_SUPERFX_SEMANTIC_TIMING_H

#include "superfx.h"

/* Logical device time for source-proven semantic RenderObjects operations.
 * This is not an instruction executor: no opcode, PC, registers or guest data
 * are executed here. Each operation has a closed-form work summary derived
 * from the bounded retail routine. Unproved operations have no estimate.
 *
 * Initialize at the actual 01:AC1D hook, whose entry opcode is already in the
 * pipeline and whose initial fetch has already been charged by the core.
 * clocks is REMAINING logical work from that boundary. The caller owns the
 * origin, pending completion and the core's >=6-credit/atomic-operation
 * observation rules; adding clocks to a host timer or a previous job is wrong.
 *
 * These operation summaries do not yet constitute a whole-job deadline.
 * A provider must prove and compose every intervening semantic operation before
 * it may use their sum to replace a RenderObjects job. */
typedef struct SuperFxSemanticTiming {
  uint64_t clocks;
  uint32_t rom_wait, ram_wait;
  uint32_t cache_valid;
  uint16_t cbr;
  uint8_t pbr, rombr, rambr, clsr, cfgr, scmr, colr, por;
  struct {
    uint16_t offset;
    uint8_t mask;
  } pixel[2];
  /* Any CACHE rebase discarded incoming valid bytes. If false, unchanged
   * initially valid lines may contain CPU-edited code and must be preserved;
   * only newly filled lines can be reconstructed from the current image. */
  bool cache_discarded;
  bool valid;
} SuperFxSemanticTiming;

bool superfx_semantic_timing_init(SuperFxSemanticTiming *out,
                                 const SuperFx *latched);

/* Counts come from the ORIGINAL 300 records before the semantic updater
 * changes them. live_alive is life!=0 && (flags&1). Fade counts require life!=0
 * and (flags&16), classified using the decremented life byte. Alive and fade
 * categories may overlap. The caller owns the pool's guest-visible mutation. */
typedef struct SuperFxParticleTimingCounts {
  uint16_t dead, live, live_alive;
  uint16_t fade_below_32, fade_at_least_32;
} SuperFxParticleTimingCounts;

/* Whole retail 01:D624 updater, through its return to 01:AC93 with that
 * return opcode prefetched. Entry opcode D624 must already be prefetched.
 * The retail cache window is D630; each loop category has one closed form,
 * with first-touch line costs composed from the latched cache state. */
bool superfx_semantic_timing_particles(
    SuperFxSemanticTiming *timing, const SuperFxParticleTimingCounts *counts);

/* Whole original RenderObjects tail-bitmap clearB0BB..B0CA, entryprefetched
 * through callerAC2Cprefetch. The caller owns zeroing5376words5600..7FFF in
 * the actual RAMBR; pixel caches are deliberately unchanged. */
bool superfx_semantic_timing_clear_bitmap_tail(SuperFxSemanticTiming *timing);

typedef enum SuperFxGridPointKind {
  kSuperFxGridBehind = 0,
  kSuperFxGridNear,
  kSuperFxGridClipX,
  kSuperFxGridClipY,
  kSuperFxGridDraw,
} SuperFxGridPointKind;

typedef struct SuperFxGridPointTiming {
  SuperFxGridPointKind kind;
  bool far_clamped; /* original nonnegative Z >0x3000 */
  bool second_plot; /* draw && original Z <0x200 */
  uint8_t x, y;     /* actual first GSU PLOT position */
} SuperFxGridPointTiming;

/* Whole original15x15 ground gridA789..A860, through callerAC3Cprefetch.
 * Decisions include every original point in row-major source order, before
 * presentation edits. Even invisible grids retain their actual origin and
 * counter writes, buffer/format changes and finalRPIX operation. */
bool superfx_semantic_timing_grid(
    SuperFxSemanticTiming *timing, const SuperFxGridPointTiming points[225]);

typedef enum SuperFxDustTrialKind {
  kSuperFxDustRejectX, kSuperFxDustRejectY, kSuperFxDustRejectZ,
  kSuperFxDustRejectViewZ, kSuperFxDustAccepted
} SuperFxDustTrialKind;

typedef struct SuperFxDustTrialTiming {
  SuperFxDustTrialKind kind;
  bool x_first, y_first, z_first; /* actual unsigned first range BCC taken */
} SuperFxDustTrialTiming;

typedef enum SuperFxDustPointKind {
  kSuperFxDustClipX, kSuperFxDustClipY, kSuperFxDustDraw
} SuperFxDustPointKind;

typedef enum SuperFxDustColourKind {
  kSuperFxDustStars, kSuperFxDustSnow, kSuperFxDustPollen
} SuperFxDustColourKind;

typedef struct SuperFxDustPointTiming {
  bool behind, far_clamped;
  uint8_t depth_relation; /* normalized Z vs256:0less,1equal,2greater */
  SuperFxDustPointKind kind;
  bool depth_colour_reset; /* original Z highbyte >=16 */
  SuperFxDustColourKind colour_kind;
  uint8_t colour, x, y;
  bool second_plot; /* actualdraw && original Z<1024 */
} SuperFxDustPointTiming;

/* Whole original dustA8A6..AAD2, callerAC44prefetched. Trials include all
 * original range/view-Z failures and their PRNG respawns, ending with the
 * 120thaccepted original point. Projection records cover those120points.
 * Z==256 projects here; Z<256 doubles then skips. These are semantic source
 * events, never visible-pixel counts or presentation particle substitutes. */
bool superfx_semantic_timing_dust(
    SuperFxSemanticTiming *timing, const SuperFxDustTrialTiming *trials,
    uint32_t trial_count, const SuperFxDustPointTiming points[120]);

/* Whole signed-eight-bit point block on the retail small-shift path
 * 01:8938..89AB. original_shift is the actual source shift word, normally0..2;
 * its original signed16(shift-3)<0 predicate selects this operation.
 * vertices is the original effective LOOP count (a zero count
 * byte means 65536 iterations), not the final number of visible vertices.
 * Entry 8938 is prefetched; returns after publishing the vertex pointer with
 * the following shape-command-consumption phase prefetched at89AC.
 * Other point encodings/shift paths require their own proved summaries. */
bool superfx_semantic_timing_vertices8_small_shift(
    SuperFxSemanticTiming *timing, uint16_t original_shift, uint32_t vertices);

/* Whole signed-sixteen-bit point block8709..878C, entered8709 prefetched,
 * ending with following command-consumption phase878D prefetched. */
bool superfx_semantic_timing_vertices16(
    SuperFxSemanticTiming *timing, uint32_t vertices);

/* Whole mirrored-sixteen-bit point block8790..881B. source_vertices counts
 * source records; each produces a mirrored output pair. Ends881C prefetched. */
bool superfx_semantic_timing_vertices16_mirrored(
    SuperFxSemanticTiming *timing, uint32_t source_vertices);

/* Whole expanded-matrix signed-eight-bit block881F..88AB, entered881F
 * prefetched, ending with command-consumption phase88AC prefetched. The
 * caller owns the original shift selection that reaches this operation. */
bool superfx_semantic_timing_vertices8_large_shift(
    SuperFxSemanticTiming *timing, uint32_t vertices);

/* Mirrored eight-bit point blocks. Small path89AF..8A47 ends8A48 prefetched;
 * expanded-matrix path88AF..8934 ends8935 prefetched. Counts source records,
 * each producing two output vertices. */
bool superfx_semantic_timing_vertices8_mirrored_small_shift(
    SuperFxSemanticTiming *timing, uint16_t original_shift,
    uint32_t source_vertices);
bool superfx_semantic_timing_vertices8_mirrored_large_shift(
    SuperFxSemanticTiming *timing, uint32_t source_vertices);

/* One ORIGINAL solid trapezoid row, including rows with no ink. The two edge
 * flags describe signed 16-bit edge advancement after this row, before the
 * source's narrow [-2048,0) clamp. They are not inferred from final pixels.
 * x/y are the original GSU PLOT coordinates, before presentation insets. */
typedef struct SuperFxSolidRowTiming {
  uint16_t pixels;
  uint8_t x, y;
  bool left_negative, left_clamped, right_negative, right_clamped;
} SuperFxSolidRowTiming;

/* Whole solid trapezoid row producer A752..A77E, entered with A752 already
 * prefetched and ending with its edge-transition phase A77F prefetched.
 * The caller supplies every source row and the actual COLR/POR in timing.
 * Texture, line, sprite and modified wireframe/wave kernels are distinct. */
bool superfx_semantic_timing_solid_rows(
    SuperFxSemanticTiming *timing, const SuperFxSolidRowTiming *rows,
    uint32_t row_count);

typedef struct SuperFxRasterPointTiming {
  int16_t x, y; /* actual original post-clip word boundary */
} SuperFxRasterPointTiming;

/* Whole original solid polygon rasterA66B ->8EADprefetched, count1 or>=3 and
 * actual material RAM0042==0. Uses raw boundary Y bytes to count original
 * min/max and ordered edge transitions, and EVERY original row from the
 * existing source span producer (including zero ink). This does not raster
 * geometry or derive clocks from final pixels. Source AND(dy1,dy2)==0 may
 * split a trapezoid even while both edges retain rows; that extra control
 * work is included. Lines and attribute kernels are distinct whole bodies. */
bool superfx_semantic_timing_raster_solid_polygon(
    SuperFxSemanticTiming *timing, const SuperFxRasterPointTiming *points,
    uint32_t count, const SuperFxSolidRowTiming *rows, uint32_t row_count);

/* Whole two-point rasterA66B ->A355 ->8EADprefetched. attributes selects
 * the real A3B2 detour when0042!=0; both then use the same four XY words.
 * Reuses the existing original integer line-point semantic
 * producer; source branch/fetch and PLOT-cache work are composed separately. */
bool superfx_semantic_timing_raster_solid_line(
    SuperFxSemanticTiming *timing, const SuperFxRasterPointTiming points[2],
    bool attributes);

/* Whole original A66B attribute dispatch and A3B2..A66A scan converter.
 * XYUV packets, duplicate bytes, edge scratch, live texture fetches and PLOTs
 * are produced once from private RAM while their semantic phases compose
 * logical time. This preserves zero-texel and reversed-span device behavior.
 * The two-point line branch is handled separately by the common line path. */
bool superfx_semantic_raster_attributes(
    SuperFxSemanticOutput *out, SuperFxSemanticTiming *timing, uint16_t count);

/* Whole retail approximate unsigned projection/clip division 9493..94B9.
 * Uses the semantic numerator/divisor, not a replay of its16 subtract steps.
 * The source halves both operands when either has its top bit set. For a
 * nonzero normalized divisor, its caller must establish a16-bit quotient
 * (normalized numerator high word < divisor), as the projection caller does.
 * return_address is the proved semantic caller's return-opcode prefetch.
 * Entry9493 must already be prefetched; no data buffer is issued here. */
bool superfx_semantic_timing_divide_unsigned(
    SuperFxSemanticTiming *timing, uint32_t numerator, uint16_t divisor,
    uint16_t return_address);

/* Whole original signed32/16 clipping division814D..8182. Operands are
 * actual signed semantic numerator/divisor, after any source LMULT. The
 * caller must establish abs(numerator)>>16 < abs(divisor) when nonzero,
 * as the bounded interpolation callers do. Zero divisor keeps the source's
 * sixteen successful subtracts. Entry814Dprefetched; caller returnprefetched.
 * Cost uses quotient popcount/lastbit, never a per-bit ISA timing loop. */
bool superfx_semantic_timing_divide_signed(
    SuperFxSemanticTiming *timing, int32_t numerator, int16_t divisor,
    uint16_t return_address);

/* Whole unsigned dominant/minor projection and saturation operation
 * 942F..9492, entered942Fprefetched. Coordinates have already had original
 * sign/dominance selection applied; depth is the original nonzero magnitude.
 * Returns with the proved outer caller opcode prefetched. */
bool superfx_semantic_timing_project_ratio(
    SuperFxSemanticTiming *timing, uint16_t dominant, uint16_t minor,
    uint16_t depth, uint16_t return_address);

typedef struct SuperFxProjectionOutcodeInput {
  int16_t projected_x, projected_y;
  int16_t vanish_x, vanish_y;
  int16_t left, right, top, bottom;
  uint16_t return_address;
} SuperFxProjectionOutcodeInput;

/* Whole source view-origin/outcode/return phase93F0..9428, entered93F0
 * prefetched. Inputs are original signed words before adding vanishing
 * point, not interpolated host screen coordinates or final visibility. */
bool superfx_semantic_timing_projection_outcodes(
    SuperFxSemanticTiming *timing, const SuperFxProjectionOutcodeInput *input);

typedef struct SuperFxProjectPointTimingInput {
  int16_t x, y, z; /* original transformed/translated camera-space words */
  int16_t vanish_x, vanish_y;
  int16_t left, right, top, bottom;
  uint16_t return_address;
} SuperFxProjectPointTimingInput;

/* Whole original signed3D-to2D point service9263..9428, including source
 * depth normalization, quadrant/dominance choice, bounded projection ratio,
 * source saturation and outcodes. Entry9263 is prefetched. */
bool superfx_semantic_timing_project_point(
    SuperFxSemanticTiming *timing, const SuperFxProjectPointTimingInput *input);

typedef struct SuperFxCameraWordPoint {
  int16_t x, y, z;
} SuperFxCameraWordPoint;

/* Whole original near-plane line clipping966B..9727. Entry966Bprefetched;
 * returns originalcalleropcodeprefetched. Mutates only caller-owned semantic
 * working endpoints, never guestRAM. status is0unchanged,-1bothbehind,1clip.
 * Crossing endpoints use source signed-word bisection and DIV2's -1=>0 rule,
 * yielding the original operands needed by subsequent point projection. */
bool superfx_semantic_timing_clip_line3d(
    SuperFxSemanticTiming *timing, SuperFxCameraWordPoint endpoints[2],
    uint16_t return_address, int *status);

/* Whole final framebuffer-flush/completion phase at retail 01:AC93. Entry
 * opcode AC93 must already be prefetched. Consumes both pixel caches and the
 * RPIX planar read, leaving the logical clock at STOP's completion boundary.
 * before_stop_clocks is the cumulative cost before issuing STOP, from the
 * init boundary. The core must have >=6 credit after that cost before it can
 * issue STOP, then charge stop_fetch_clocks atomically even when it overshoots
 * credit. This function neither clears the real GO bit nor delivers its IRQ. */
typedef struct SuperFxSemanticStopTiming {
  uint64_t before_stop_clocks;
  uint64_t stop_fetch_clocks;
} SuperFxSemanticStopTiming;

bool superfx_semantic_timing_finish_renderobjects(
    SuperFxSemanticTiming *timing, SuperFxSemanticStopTiming *stop);

typedef enum SuperFxRenderSemanticOperation {
  kSuperFxRenderClearTail,     /* B0BB -> AC2C */
  kSuperFxRenderGroundGrid,    /* A789 -> AC3C */
  kSuperFxRenderSpaceDust,     /* A8A6 -> AC44 */
  kSuperFxRenderShadowView,    /* AC97 -> AC5A */
  kSuperFxRenderNormalView,    /* AC97 -> AC63 */
  kSuperFxRenderBoostMeter,    /* AF81 -> AC76 */
  kSuperFxRenderDamageMeter,   /* AFB8 -> AC7B */
  kSuperFxRenderBossMeter,     /* AFED -> AC80 */
  kSuperFxRenderHud,           /* D76B -> AC85 */
  kSuperFxRenderParticleUpdate,/* D624 -> AC93 */
} SuperFxRenderSemanticOperation;

typedef struct SuperFxRenderTimingInputs {
  bool clear_tail;       /* low byte of actual RAMword01B2 */
  int16_t ground_or_dust;/* full signed RAMword019E */
  bool shadows;          /* actual RAMword01A0 bit3 */
  bool meters;           /* low byte of actual RAMword021C */
  bool particles;        /* full RAMword1A28 nonzero */
} SuperFxRenderTimingInputs;

/* Every called operation MUST provide its entire source-proven cost and
 * post-device state, through the caller-opcode prefetch. Returning false
 * invalidates the whole provider preparation; no zero-cost substitute or
 * partial native publication is allowed. The model never executes guest ISA.
 * Input fields represent the original values at their actual read phases;
 * an operation that changes one must update the caller's working input view.
 * Guest-visible output writes remain the output provider's responsibility. */
typedef bool SuperFxRenderSemanticCallee(
    void *context, SuperFxSemanticTiming *timing,
    SuperFxRenderSemanticOperation operation);

/* Whole real01AC1D wrapper and finalcompletion, chronologically composing
 * every actually selected whole callee. This is usable as a deadline only
 * when ALL invoked callbacks are proved and implemented for the actual job. */
bool superfx_semantic_timing_renderobjects(
    SuperFxSemanticTiming *timing, SuperFxRenderTimingInputs *inputs,
    SuperFxRenderSemanticCallee *callee, void *context,
    SuperFxSemanticStopTiming *stop);

typedef enum SuperFxViewSemanticStage {
  kSuperFxViewBeginRecord, /* input observation only; timing argument isNULL */
  kSuperFxViewSkipRecord,
  kSuperFxViewShape,
  kSuperFxViewText,
  kSuperFxViewScaledSprite,
  kSuperFxViewParticleObject,
  kSuperFxViewReadNext,    /* input observation only; timing argument isNULL */
} SuperFxViewSemanticStage;

typedef struct SuperFxViewRecordTimingInput {
  uint16_t address, next;
  uint8_t flags; /* original record+7, before presentation substitutions */
  bool shadow;
} SuperFxViewRecordTimingInput;

/* BeginRecord reads original semantic input into flags; ReadNext observes
 * the actual working next pointer AFTER the body's effects. These input
 * callbacks receive timingNULL and represent no executed guest operation.
 * The selected whole object callback MUST account for ALL original common
 * input/setup/selection work fromACA6prefetched throughAF6Cprefetched, plus
 * its complete object service. Skip is a real positive-cost whole path.
 * Missing body returnsfalse; neither an empty model nor leaf-only timing is
 * a whole object. No program-counter or instruction callback is provided. */
typedef bool SuperFxViewSemanticCallee(
    void *context, SuperFxSemanticTiming *timing,
    SuperFxViewSemanticStage stage, SuperFxViewRecordTimingInput *record);

/* Whole ordered source viewAC97..AF80. The actual head021E is read from the
 * provider's current semantic working data; each visited original record is
 * processed once in linked order. A cyclic list declines transactionally.
 * shadow selects the actualAC5A orAC63 caller return, respectively. */
bool superfx_semantic_timing_view(
    SuperFxSemanticTiming *timing, uint16_t head, bool shadow,
    SuperFxViewSemanticCallee *callee, void *context);

/* Whole original per-record input/shadow prefixACA6..AD33. It includes
 * particle-counter clear, record preservation, angle/flag/header reads and
 * original normal/shadow translations. A source-ineligible record returns
 * skipped=true withAF6Cprefetched; otherwiseAD34 is prefetched. Every chosen
 * whole object callback starts by composing this common semantic phase. */
bool superfx_semantic_timing_view_record_prefix(
    SuperFxSemanticTiming *timing, uint8_t original_flags, bool shadow,
    bool *skipped);

/* Continue a non-skipped record fromAD34 through its original semantic
 * kind choice. Particle endsAD40prefetched; textAD9B; shape/scaled-sprite
 * share material/header preparation atADD5. Their later sprite test remains
 * part of that whole material operation, not a zero-cost omitted branch. */
bool superfx_semantic_timing_view_record_classification(
    SuperFxSemanticTiming *timing, uint8_t original_flags, bool shadow,
    SuperFxViewSemanticStage *stage);

typedef struct SuperFxViewMaterialTimingInput {
  uint8_t flags;
  bool shadow;
  uint16_t record_colour; /* original record colour override */
  uint16_t header_colour; /* base/shadow header before LOD selection */
  uint16_t default_colour;/* original RAM1A2A */
  uint16_t depth;         /* original normal/shadow camera Z word, unsigned */
} SuperFxViewMaterialTimingInput;

/* Whole common shape/sprite material/header/LOD preparationADD5..AEBA.
 * EntryADD5prefetched; endsAEBBprefetched before the original sprite test.
 * Includes original colour selection, shift/base-header preservation,
 * selected LOD pointers/bank, original-header restoration and animation
 * fields. The caller owns semantic guest writes and the selected live data. */
bool superfx_semantic_timing_view_material(
    SuperFxSemanticTiming *timing, const SuperFxViewMaterialTimingInput *input);

typedef struct SuperFxViewDrawTimingInput {
  uint8_t flags;
  bool shadow, points_nonzero, faces_nonzero;
  int16_t camera_x, camera_y, camera_z;
  uint16_t base_size; /* original base/shadow header+10, beforeLOD */
} SuperFxViewDrawTimingInput;

typedef enum SuperFxViewDrawOperation {
  kSuperFxViewDrawObject8456, /* whole object service8456 -> AF6C */
  kSuperFxViewDrawSpriteCCA8, /* whole scaled spriteCCA8 -> AEF1 */
} SuperFxViewDrawOperation;

typedef bool SuperFxViewDrawCallee(
    void *context, SuperFxSemanticTiming *timing,
    SuperFxViewDrawOperation operation);

/* Complete original sprite-choice/shape-cull/draw dispatchAEBB..AF6B.
 * EntersAEBBprefetched after material and endsAF6Cprefetched. All source
 * fields/publications/culling paths are modeled; an actually called object
 * or sprite MUST supply its complete exact semantic callee, not leaf costs. */
bool superfx_semantic_timing_view_draw(
    SuperFxSemanticTiming *timing, const SuperFxViewDrawTimingInput *input,
    SuperFxViewDrawCallee *callee, void *context);

struct SuperFxStarFoxMeterInputs;
struct SuperFxStarFoxHudInputs;

typedef struct SuperFxObjectTimingInput {
  bool shadow; /* original low byte of RAM01A2 is nonzero */
  uint8_t depth_offset; /* original low byte of RAM01A4 */
  uint8_t depth_group; /* actual init_material result, 0..3 */
  uint8_t shape_bank;  /* actual RAM001C low byte */
  uint16_t shift;     /* original RAM0032 */
  uint16_t angles[3]; /* original full RAM0020/22/24, before negation */
} SuperFxObjectTimingInput;

typedef enum SuperFxObjectSemanticStage {
  kSuperFxObjectPointFaceStreams,
} SuperFxObjectSemanticStage;

/* This is one whole original ordered point/projection/face stream, beginning
 * with86E4prefetched (TO15 before the first command GETB). It MUST account
 * for the actual selected command path, original projection and outcode
 * decisions, ordered faces and all called primitives, through8EBCprefetched.
 * The stream must have consumed its pushed8EBC marker, leaving the8456
 * caller on top of the original stack. A source early exit via8ECB runs
 * RPIX/POP to8EBCself once before this boundary, as face_handoff models.
 * Host observer callback order is not the original stream's execution order.
 * Any unsupported selected body declines the entire job transactionally. */
typedef bool SuperFxObjectSemanticCallee(
    void *context, SuperFxSemanticTiming *timing,
    SuperFxObjectSemanticStage stage);

/* Whole original8456 object service through AF6Cprefetched. The controller
 * owns material initialization, matrix/lighting/packing, stream setup and
 * the final RPIX/stack return. The mandatory stream callback owns everything
 * between those complete phases; no leaf-only or zero-cost substitute is a
 * complete object deadline. Guest outputs remain the provider's work. */
bool superfx_semantic_timing_object8456(
    SuperFxSemanticTiming *timing, const SuperFxObjectTimingInput *input,
    SuperFxObjectSemanticCallee *callee, void *context);

typedef struct SuperFxPointCommandTimingInput {
  uint32_t address, target, table_entry; /* live-image data path, not code PCs */
  int16_t relative;
  uint8_t opcode, source_count; /* original command/count bytes */
} SuperFxPointCommandTimingInput;

/* Complete ordered point command stream86E4prefetched ->8A4Bprefetched.
 * Includes the actual low-half command-dispatch aliases, animation modulo,
 * relative data jumps and all six vertex forms. The supplied selected path
 * MUST end with the original EndPoints command0C; missing/unsupported paths
 * invalidate the whole model. Endpoint projection and face work follow.
 * animation_frame is the actual RAM0044 word; the source uses its low6bits.
 * Metadata comes from the existing decoder, not a second ISA/data parser. */
bool superfx_semantic_timing_point_commands(
    SuperFxSemanticTiming *timing, const SuperFxPointCommandTimingInput *commands,
    uint32_t command_count, uint16_t shift, uint16_t animation_frame);

struct SuperFxStarFoxFastProjectedPoint;
struct SuperFxStarFoxFastBatchResult;
/* Complete original fast endpoint8A4Bprefetched ->8B57prefetched. Uses the
 * actual sequential batch's semantic branches, including near/far clamp,
 * reciprocal lookup, source outcodes and restored shape-pointer ROM wait.
 * This is distinct from the general9263 service used by new intersections. */
bool superfx_semantic_timing_project_fast_batch(
    SuperFxSemanticTiming *timing,
    const struct SuperFxStarFoxFastProjectedPoint *points, uint32_t count,
    const struct SuperFxStarFoxFastBatchResult *result);

/* Whole original object-outcode/face-pointer handoff8B57..8B80. Rejection
 * ends8EBCprefetched after its real RPIX/self-return; accepted objects end
 * 8B7E TO15prefetched before the
 * first face-command GETB. The provider owns the source0054 onscreen flag. */
bool superfx_semantic_timing_face_handoff(
    SuperFxSemanticTiming *timing, uint16_t aggregate_outcode, bool *rejected);

/* Whole original FinishModel8EBC RPIX/stack-pop through its actual caller
 * prefetch. This also serves a source command00 inside BSP collection or
 * replay; return_address is that call's real pushed original return word.
 * Source mshape_jsr returns8BC7/8BE8/8C29 re-execute their INC14 delay byte. */
bool superfx_semantic_timing_finish_object(
    SuperFxSemanticTiming *timing, uint16_t return_address);

/* One original SHAPE DATA command dispatch, entered at its proved TO15
 * consumption phase. command is an asset command byte, never an ISA opcode.
 * The fixed retail command table supplies its whole stub target. Includes
 * the GETB/INC14 delay and low-half code alias, ending selected bodyprefetched.
 * Existing decoded semantic paths own data selection and body composition. */
bool superfx_semantic_timing_shape_command(
    SuperFxSemanticTiming *timing, uint16_t consume_address, uint8_t command);

/* Whole plain POP_PC86E7..86EB used by the actual data Quit commands.
 * Entry86E7prefetched; actual callerprefetched. Output owns the real stack
 * word/pop; this operation has no RPIX or other framebuffer flush. */
bool superfx_semantic_timing_shape_return(
    SuperFxSemanticTiming *timing, uint16_t return_address);

/* Whole observed face-stream command50 at8CA2. Retail calls the A787
 * JMP11/NOP stub after material/metadata setup; it does not invoke a sprite
 * raster. Begin ends904Fprefetched or early8D04next-command-prefetched;
 * material returns8CD3, and end reaches8CFFnext-command-prefetched. */
bool superfx_semantic_timing_face_sprite_begin(
    SuperFxSemanticTiming *timing, bool depth_rejected);
bool superfx_semantic_timing_face_sprite_end(
    SuperFxSemanticTiming *timing, bool halve_size, uint8_t shape_bank);

/* Whole visibility-cache command30 at919A. onscreen is original0054 bit4000
 * at this phase; count is its actual LOOP count1..65536. Fullword body ends
 * 9208TO15prefetched; onscreenbyte body9253TO15prefetched. Caller then prices
 * the next actual data-command dispatch. Source visibility values themselves
 * are shared with output/BSP/face decisions, not inferred from host draws. */
bool superfx_semantic_timing_visibilities(
    SuperFxSemanticTiming *timing, bool onscreen, uint32_t count);

typedef struct SuperFxFaceTimingInput {
  uint8_t count; /* original positive face header, before masking low6bits */
  uint8_t visibility; /* actual cached byte0E72+index; line path does not read */
  uint16_t expansion; /* actual RAM0048 at this face phase */
} SuperFxFaceTimingInput;

typedef enum SuperFxFaceSemanticStage {
  kSuperFxFaceBegin, /* input observation only; timing isNULL */
  kSuperFxFacePolygon, /* visible polygon8D51prefetched ->8D14prefetched */
  kSuperFxFaceLine,    /* line8D54prefetched ->8D14prefetched */
  kSuperFxFaceBackExpansion, /*8F3Aprefetched ->8D14prefetched */
} SuperFxFaceSemanticStage;

typedef bool SuperFxFaceSemanticCallee(
    void *context, SuperFxSemanticTiming *timing, SuperFxFaceSemanticStage stage,
    uint32_t index, SuperFxFaceTimingInput *face);

typedef struct SuperFxFaceGroupTimingEnd {
  bool returned; /* terminalFF popped original caller; otherwise next command */
  uint16_t consume_address; /*8D0C TO15 when !returned;0 otherwise */
} SuperFxFaceGroupTimingEnd;

/* Whole original Faces command14 at8D14, through all selected faces and its
 * actual negative terminal. FF returns originalcaller prefetched; another
 * negative header ends8D0C TO15prefetched for the next asset command.
 * Each selected face callback MUST cover its complete material, geometry,
 * clipping and draw operation through8D14prefetched. Backface skip/face
 * header/terminal costs are owned centrally; no host visibility estimate.
 * Begin receives timingNULL and a mutable copy of this face's metadata to
 * refresh actual cached visibility/0048 after prior faces' guest effects. */
bool superfx_semantic_timing_face_group(
    SuperFxSemanticTiming *timing, const SuperFxFaceTimingInput *faces,
    uint32_t count, uint8_t terminal, uint16_t return_address,
    SuperFxFaceSemanticCallee *callee, void *context,
    SuperFxFaceGroupTimingEnd *end);

typedef struct SuperFxFaceBodyTimingInput {
  uint16_t count, expansion; /* original low6 count, RAM0048 */
  uint16_t attributes; /* actual material result RAM0042 */
  uint16_t aggregate_outcode; /* OR from source sequential vertex-copy reads */
  uint16_t result_count; /* exact callee result, updated at each clip stage */
  uint8_t shape_bank; /* actual RAM001C */
} SuperFxFaceBodyTimingInput;

typedef enum SuperFxFaceBodySemanticStage {
  kSuperFxFaceMaterial904F, /*904F ->8D59prefetched; may update attributes */
  kSuperFxFaceExpanded8ECE, /*8ECE ->8D14prefetched, whole expanded face */
  kSuperFxFaceClip3D9728, /*9728 ->8E6Bprefetched; updates result_count */
  kSuperFxFaceClipSolidA010, /*A010 ->8E8Bprefetched; updates result_count */
  kSuperFxFaceClipAttributes988B, /*988B ->8E9C; updates result_count */
  kSuperFxFaceRasterA66B, /*A66B ->8EADprefetched; complete ordered raster */
} SuperFxFaceBodySemanticStage;

typedef bool SuperFxFaceBodySemanticCallee(
    void *context, SuperFxSemanticTiming *timing,
    SuperFxFaceBodySemanticStage stage, SuperFxFaceBodyTimingInput *input);

/* Complete visible polygon8D51 or line8D54 through8D14prefetched. Includes
 * real material call, source full vertex-copy operation, original outcode
 * rejection/clip selection, raster call and all returns/restoration. Every
 * actually selected callee MUST supply its complete cost and semantic result.
 * line=true selects original8D54; back-expansion8F3A is a distinct operation. */
bool superfx_semantic_timing_face_body(
    SuperFxSemanticTiming *timing, bool line, SuperFxFaceBodyTimingInput *input,
    SuperFxFaceBodySemanticCallee *callee, void *context);

struct SuperFxStarFoxMaterialStep;
struct SuperFxStarFoxMaterial;

/* Shared original8E38 outcode/clip/raster/return continuation, reached by
 * both ordinary projected-copy and face expansion producers. */
bool superfx_semantic_timing_face_finish(
    SuperFxSemanticTiming *timing, SuperFxFaceBodyTimingInput *input,
    SuperFxFaceBodySemanticCallee *callee, void *context);

/* Whole original face-expansion setup and per-vertex projection operations.
 * Back-facing expansion owns its separate material call. init_y_negative is
 * the actual wrapped Q15 normal dot before the original downward-Y choice. */
bool superfx_semantic_timing_expand_prepare(
    SuperFxSemanticTiming *timing, bool back, bool init_y_negative,
    const struct SuperFxStarFoxMaterialStep *steps, uint32_t step_count,
    const struct SuperFxStarFoxMaterial *material);
bool superfx_semantic_timing_expand_point(
    SuperFxSemanticTiming *timing, bool back,
    const SuperFxProjectPointTimingInput *point, bool last);

typedef struct SuperFxClipSolidMemory {
  bool (*read_word)(void *context, uint16_t address, uint16_t *value);
  bool (*store_word)(void *context, uint16_t address, uint16_t value);
} SuperFxClipSolidMemory;

/* Whole original solid 2D clipA010..A354, including its two-point line
 * branch9D3A..A00F, through actual8E8Bcaller prefetched. This is the one
 * semantic word-geometry algorithm shared with publication, not only counts.
 * Memory hooks operate on actual private RAM using low/address^1 word order.
 * It reads/writes0982/0A02 and original40/86/stack in source order, preserving
 * overlapping input/output/closure buffers. Final geometry is at0982; count
 * is the source result (line branch returns2). No immutable point snapshot.
 * Unsupported 16-bit buffer-pointer wrap declines the entire private job. */
bool superfx_semantic_timing_clip_solid(
    SuperFxSemanticTiming *timing, uint16_t count, uint16_t return_address,
    uint16_t *stack_pointer, const SuperFxClipSolidMemory *memory, void *context,
    uint16_t *result_count);

bool superfx_semantic_timing_create_object_matrix(SuperFxSemanticTiming *timing);
bool superfx_semantic_timing_transpose_object_matrix(SuperFxSemanticTiming *timing);
bool superfx_semantic_timing_multiply_object_matrix(
    SuperFxSemanticTiming *timing, uint16_t return_address);

bool superfx_semantic_timing_boost_meter(
    SuperFxSemanticTiming *timing, const struct SuperFxStarFoxMeterInputs *inputs);
bool superfx_semantic_timing_damage_meter(
    SuperFxSemanticTiming *timing, const struct SuperFxStarFoxMeterInputs *inputs);
bool superfx_semantic_timing_boss_meter(
    SuperFxSemanticTiming *timing, const struct SuperFxStarFoxMeterInputs *inputs);
bool superfx_semantic_timing_hud(
    SuperFxSemanticTiming *timing, const struct SuperFxStarFoxHudInputs *inputs);

/* Complete BSP command3C:8B81prefetched ->8EBCprefetched, including the
 * final FinishModel self-return that consumes the enclosing8EBC marker.
 * The outer8456 caller is therefore on top of the shared stack. These are
 * decoded shape-data commands, not guest instructions. RAM hooks use source
 * word order: low at address, high at address^1, including odd/wrapped words.
 * They operate on the provider's private semantic output. */
typedef struct SuperFxBspTimingCommand {
  uint8_t opcode;
  bool visible, has_alternate;
  uint16_t face_batch, fallthrough, alternate;
} SuperFxBspTimingCommand;

typedef struct SuperFxBspTimingCallbacks {
  bool (*command)(void *context, uint16_t address,
                  SuperFxBspTimingCommand *command);
  bool (*read_word)(void *context, uint16_t address, uint16_t *value);
  bool (*store_word)(void *context, uint16_t address, uint16_t value);
  /* Original00 performs its actual0,0 RPIX/flush before popping its caller.
   * Timing is owned by finish_object; this hook owns actual pixel effects. */
  bool (*finish_pixels)(void *context);
  /* Mandatory WHOLE selected face stream,8C27prefetched ->8C29prefetched.
   * Includes its actual terminal return/pop, using this shared stack cursor.
   * Any unsupported selected body declines the entire private job. */
  bool (*face_batch)(void *context, SuperFxSemanticTiming *timing,
                     uint16_t address, uint16_t *stack_pointer);
} SuperFxBspTimingCallbacks;

bool superfx_semantic_timing_bsp(
    SuperFxSemanticTiming *timing, uint16_t root_address,
    uint16_t *stack_pointer, uint32_t command_budget,
    const SuperFxBspTimingCallbacks *callbacks, void *context);

struct SuperFxStarFoxMaterialStep;
struct SuperFxStarFoxMaterial;

/* Whole904F material operation through its actual caller8D59prefetched.
 * Uses the same selected descriptor trace/output branches as the native
 * material service. The source footprint is proved uncached at the selected
 * callers; the possibly-cached return fetch is composed separately. */
bool superfx_semantic_timing_material(
    SuperFxSemanticTiming *timing,
    const struct SuperFxStarFoxMaterialStep *steps, uint32_t count,
    const struct SuperFxStarFoxMaterial *material, uint16_t return_address);

struct SuperFxStarFoxClip3d;

/* Whole9728..988A copied/near-clipped/projected geometry through8E6B.
 * Trace is the actual ordered live-RAM semantic output, not host renderer
 * visibility or a fresh read of source buffers after they have been changed. */
bool superfx_semantic_timing_clip3d(
    SuperFxSemanticTiming *timing, const struct SuperFxStarFoxClip3d *trace);

struct SuperFxStarFoxAttrClipSummary;
struct SuperFxStarFoxAttrClipEdge;

/* Whole four-plane XYUV clipping988B..9D39, caller8E9Cprefetched. The
 * source renderer's actual ordered edge/division trace is authoritative;
 * an immutable host polygon or generic clipping result is not substituted. */
bool superfx_semantic_timing_clip_attr(
    SuperFxSemanticTiming *timing,
    const struct SuperFxStarFoxAttrClipSummary *summary,
    const struct SuperFxStarFoxAttrClipEdge *edges, uint32_t edge_count);

#endif
