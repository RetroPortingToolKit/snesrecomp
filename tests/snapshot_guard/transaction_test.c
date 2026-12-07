static size_t dsp_clock_offset;
static void find_clock(SaveLoadInfo *info, void *data, size_t size) {
    MemorySli *s = (MemorySli *)info;
    if (data == &dsp.clk) dsp_clock_offset = s->position;
    s->position += size;
}

/* A title execution position (a fiber's stack, on the titles that have one):
 * the chunk a rollback blob carries between the guest blob and the residue. */
static uint8_t exec_position;
static unsigned exec_loads;
static size_t exec_save(void *out, size_t capacity) {
    if (capacity < 3) return 0;
    uint8_t *p = out; p[0] = 'X'; p[1] = 'P'; p[2] = exec_position;
    return 3;
}
static size_t exec_bound(void) { return 3; }
static int exec_load(const void *in, size_t size) {
    const uint8_t *p = in;
    if (size != 3 || p[0] != 'X' || p[1] != 'P') return 0;
    exec_position = p[2]; ++exec_loads;
    return 1;
}

/* A state_save_extra chunk past the core's 1 MiB allowance, as the beam-frame
 * driver's raster state puts every title on that driver. */
static uint8_t big_extra[1536 * 1024];
static unsigned big_saves;
static void save_big(SaveLoadInfo *s) { ++big_saves; s->func(s, big_extra, sizeof(big_extra)); }
static void load_big(SaveLoadInfo *s, uint32_t version) {
    (void)version; s->func(s, big_extra, sizeof(big_extra));
}

int main(void) {
    machine.cpu=&cpu; machine.apu=&apu; machine.dma=&dma; machine.ppu=&ppu;
    machine.cart=&cart; machine.ram=ram; apu.dsp=&dsp; apu.spc=&spc;
    cart.ram=sram; cart.ramSize=sizeof(sram); g_rtl_game_info=&game;
    cpu.a=0x1234; host_extra=17; ram[70]=8;
    unsigned char *snapshot=malloc(1024*1024); assert(snapshot);
    size_t size=RtlSaveSnapshotToMemory(snapshot,1024*1024); assert(size>0x20000);
    /* Malformed new clock indices are rejected before any guest publication. */
    MemorySli locate={{&find_clock},snapshot,1024*1024,8,true,false};
    cpu_saveload(&cpu,&locate.base); apu_saveload(&apu,&locate.base);
    assert(dsp_clock_offset);
    const size_t bad_clock_fields[]={offsetof(DspClock,step),offsetof(DspClock,echoHistPos),
        offsetof(DspClock,v)+offsetof(DspClockVoice,bufPos)};
    for(unsigned i=0;i<sizeof(bad_clock_fields)/sizeof(*bad_clock_fields);++i) {
        size_t at=dsp_clock_offset+bad_clock_fields[i]; uint8_t saved=snapshot[at];
        snapshot[at]=255;
        unsigned loads=extra_loads, resets=audio_resets;
        DspClock saved_clock=dsp.clk; uint16_t saved_a=cpu.a;
        assert(!RtlLoadSnapshotFromMemory(snapshot,size));
        assert(!memcmp(&saved_clock,&dsp.clk,sizeof(saved_clock)) && cpu.a==saved_a);
        assert(extra_loads==loads && audio_resets==resets);
        snapshot[at]=saved;
    }
    cpu.a=0x5678; cpu.e=true; ram[70]=9; host_extra=42;
    const Cpu before_cpu=cpu; const Snes before_snes=machine;
    static Apu before_apu; static Dsp before_dsp; static Ppu before_ppu;
    before_apu=apu; before_dsp=dsp; before_ppu=ppu;
    const Dma before_dma=dma; const Spc before_spc=spc;
    unsigned char before_ram[sizeof(ram)], before_sram[sizeof(sram)];
    memcpy(before_ram,ram,sizeof(ram)); memcpy(before_sram,sram,sizeof(sram));
    size_t jp_size; const void *jp=joypad_state_blob(&jp_size);
    unsigned char before_jp[256]; assert(jp_size<=sizeof(before_jp)); memcpy(before_jp,jp,jp_size);
    const size_t cuts[]={9,300,size/2,size-sizeof(host_extra)-1,size-1};
    RtlGameInfo guest_check=game; guest_check.snapshot_preflight=NULL;
    unsigned before_captures=save_captures, before_loads=extra_loads;
    snes_saveload_set_version(7);
    uint32_t queried_version;
    assert(RtlSnapshotGuestSize(&queried_version)==size-sizeof(host_extra));
    assert(queried_version==RTL_SAV_VERSION && snes_saveload_get_version()==7);
    assert(!memcmp(&cpu,&before_cpu,sizeof(cpu)));
    for(size_t i=0;i<sizeof(cuts)/sizeof(cuts[0]);i++) {
        /* Guest truncations must exercise the guest walk, not be intercepted
         * by the optional title preflight. Only the last cut is in the chunk. */
        g_rtl_game_info=cuts[i]<size-sizeof(host_extra) ? &guest_check : &game;
        assert(!RtlLoadSnapshotFromMemory(snapshot,cuts[i]));
        assert(!memcmp(&cpu,&before_cpu,sizeof(cpu)));
        assert(!memcmp(&machine,&before_snes,sizeof(machine)));
        assert(!memcmp(&apu,&before_apu,sizeof(apu)) && !memcmp(&dsp,&before_dsp,sizeof(dsp)));
        assert(!memcmp(&ppu,&before_ppu,sizeof(ppu)) && !memcmp(&dma,&before_dma,sizeof(dma)));
        assert(!memcmp(&spc,&before_spc,sizeof(spc)) && !memcmp(ram,before_ram,sizeof(ram)));
        assert(!memcmp(sram,before_sram,sizeof(sram)) && !memcmp(jp,before_jp,jp_size));
        assert(ram[70]==9 && host_extra==42 && !audio_resets && !reconciled && !presentation_resets && !locks);
        assert(snes_saveload_get_version()==7);
        assert(save_captures==before_captures && extra_loads==before_loads);
        FILE *f=fopen("truncated.sav","wb"); assert(f);
        assert(fwrite(snapshot,1,cuts[i],f)==cuts[i]); assert(!fclose(f));
        assert(!RtlLoadSnapshot("truncated.sav"));
        assert(!memcmp(&cpu,&before_cpu,sizeof(cpu)) && host_extra==42 && !audio_resets);
    }
    g_rtl_game_info=&game;
    /* Reject malformed PPU metadata before the live serializer sees it. */
    MemorySli prefix={{&memory_sli_func},NULL,0,8,true,false};
    cpu_saveload(&cpu,&prefix.base); apu_saveload(&apu,&prefix.base); dma_saveload(&dma,&prefix.base);
    snapshot[prefix.position]^=1;
    assert(!RtlLoadSnapshotFromMemory(snapshot,size)); snapshot[prefix.position]^=1;
    assert(!memcmp(&cpu,&before_cpu,sizeof(cpu)) && !audio_resets);
    assert(!RtlLoadSnapshotFromMemory(snapshot,RTL_SAV_MAX_SIZE+1));
    RtlGameInfo rejecting=game; rejecting.snapshot_preflight=title_preflight;
    g_rtl_game_info=&rejecting; assert(!RtlLoadSnapshotFromMemory(snapshot,size));
    assert(!memcmp(&cpu,&before_cpu,sizeof(cpu)) && host_extra==42 && !audio_resets);
    g_rtl_game_info=&game;
    assert(load_sequence==0);
    assert(RtlLoadSnapshotFromMemory(snapshot,size));
    assert(load_sequence==1);
    assert(cpu.a==0x1234 && ram[70]==8 && host_extra==17);
    assert(reconciled==1 && presentation_resets==1 && audio_resets==1 && !locks);
    /* The same guest load used by rollback preserves an actively consuming
     * host queue and resampler. The snapshot's queue is empty, so exposing it
     * at even one unlock fails the deterministic device observer. */
    dsp.sampleRead=100; dsp.sampleWrite=108;
    for (unsigned i=0;i<sizeof(dsp.sampleBuffer)/sizeof(dsp.sampleBuffer[0]);++i)
        dsp.sampleBuffer[i]=(int16_t)(i*17);
    dsp_output_ring_save(&dsp,&expected_audio);
    watch_audio=true; s_rollback_load=true;
    unsigned prior_audio_resets=audio_resets;
    assert(RtlLoadSnapshotFromMemory(snapshot,size));
    watch_audio=false; s_rollback_load=false;
    assert(audio_observations>=2 && audio_resets==prior_audio_resets && !locks);
    assert(dsp.sampleRead==expected_audio.read && dsp.sampleWrite==expected_audio.write);
    /* An unchanged consumer may load an older chunk smaller than its current
     * save output. Its save callback must never run as input validation. */
    RtlGameInfo legacy=game; legacy.state_load_extra=load_variable;
    legacy.snapshot_preflight=NULL;
    g_rtl_game_info=&legacy;
    size_t legacy_core=size-sizeof(host_extra);
    unsigned captures_before=save_captures;
    unsigned loads_before=extra_loads;
    snapshot[legacy_core]=17; host_extra=42;
    assert(RtlLoadSnapshotFromMemory(snapshot,legacy_core+1));
    assert(host_extra==17 && save_captures==captures_before);
    assert(extra_loads==loads_before+1);
    FILE *legacy_file=fopen("legacy.sav","wb"); assert(legacy_file);
    assert(fwrite(snapshot,1,legacy_core+1,legacy_file)==legacy_core+1);
    assert(!fclose(legacy_file)); host_extra=42;
    assert(RtlLoadSnapshot("legacy.sav") && host_extra==17);
    assert(save_captures==captures_before);
    assert(extra_loads==loads_before+2);
    /* The current four-byte extension remains accepted without validators. */
    host_extra=42;
    assert(RtlLoadSnapshotFromMemory(snapshot,size) && host_extra==17);
    assert(extra_loads==loads_before+3 && save_captures==captures_before);
    const Cpu legacy_cpu=cpu;
    assert(!RtlLoadSnapshotFromMemory(snapshot,legacy_core-1));
    assert(save_captures==captures_before && extra_loads==loads_before+3);
    assert(!memcmp(&cpu,&legacy_cpu,sizeof(cpu)));
    /* A consumer without an extension loader historically ignores trailing
     * chunks; do not turn those saves into new compatibility errors. */
    RtlGameInfo no_loader=legacy; no_loader.state_load_extra=NULL;
    g_rtl_game_info=&no_loader; host_extra=42;
    assert(RtlLoadSnapshotFromMemory(snapshot,legacy_core+1) && host_extra==42);
    assert(save_captures==captures_before && extra_loads==loads_before+3);
    /* No generic transaction is promised for an opaque legacy callback. It
     * runs once on the live state; a late short-read retains original effects.
     * A title must opt into pure preflight to reject such a chunk earlier. */
    g_rtl_game_info=&legacy; cpu.a=0x5678;
    unsigned resets_before=audio_resets;
    assert(!RtlLoadSnapshotFromMemory(snapshot,legacy_core+2));
    assert(cpu.a==0x1234 && host_extra==42);
    assert(extra_loads==loads_before+4 && save_captures==captures_before);
    assert(audio_resets==resets_before);
    /* A validator accepts an older one-byte chunk and rejects corrupt chunks
     * without running a mutating title loader or resetting host delivery. */
    RtlGameInfo variable=game; variable.state_load_extra=load_variable;
    variable.snapshot_preflight=validate_title_extra; g_rtl_game_info=&variable;
    size_t core=size-sizeof(host_extra); host_extra=42;
    unsigned old_resets=audio_resets, old_generation=s_state_generation;
    snapshot[core]=99;
    assert(!RtlLoadSnapshotFromMemory(snapshot,size));
    assert(host_extra==42 && audio_resets==old_resets && s_state_generation==old_generation);
    snapshot[core]=17;
    assert(RtlLoadSnapshotFromMemory(snapshot,core+1)); assert(host_extra==17);
    /* The current version and guest-only states keep loading. */
    g_rtl_game_info=&legacy;
    uint8_t pending = 0;
    machine.cpuDmaRequest = &pending;
    for (uint32_t version = RTL_SAV_VERSION_MIN; version <= RTL_SAV_VERSION; version++) {
        uint32_t header[2] = {RTL_SAV_MAGIC, version};
        MemorySli out={{&memory_sli_func},snapshot,1024*1024,0,true,false};
        memory_sli_func(&out.base,header,sizeof(header));
        pending = 2;
        machine.dmaGrantClock = 150; machine.dmaStartup = 17;
        machine.dmaTail = 23; machine.dmaMaster = 57;
        snes_saveload_set_version(version); snes_saveload(&machine,&out.base);
        pending = 5;
        machine.dmaGrantClock = machine.dmaStartup = machine.dmaTail = machine.dmaMaster = 99;
        assert(!out.error); assert(RtlLoadSnapshotFromMemory(snapshot,out.position));
        assert(pending == 2 && machine.dmaGrantClock == 150 && machine.dmaStartup == 17 &&
               machine.dmaTail == 23 && machine.dmaMaster == 57);
    }
    {
        /* A truncated current state leaves the pending DMA request untouched. */
        uint32_t header[2]={RTL_SAV_MAGIC,RTL_SAV_VERSION};
        MemorySli out={{&memory_sli_func},snapshot,1024*1024,0,true,false};
        memory_sli_func(&out.base,header,sizeof(header));
        snes_saveload_set_version(header[1]); snes_saveload(&machine,&out.base);
        uint8_t armed=5; machine.cpuDmaRequest=&armed;
        machine.dmaGrantClock=1400; machine.dmaStartup=12;
        machine.dmaTail=4; machine.dmaMaster=48;
        assert(RtlSnapshotGuestSize(NULL)==out.position);
        assert(!RtlLoadSnapshotFromMemory(snapshot,out.position-1));
        assert(armed==5 && machine.dmaGrantClock==1400 && machine.dmaStartup==12 &&
               machine.dmaTail==4 && machine.dmaMaster==48);
        assert(RtlLoadSnapshotFromMemory(snapshot,out.position));
        assert(armed==2 && machine.dmaGrantClock==150 && machine.dmaMaster==57);
        machine.cpuDmaRequest=NULL;
    }
    /* Only the current layout loads: the previous version is rejected. */
    const uint32_t unsupported[] = {16, 17, 18, RTL_SAV_VERSION - 1u, RTL_SAV_VERSION + 1u, 0x58480001u};
    for (size_t i = 0; i < sizeof unsupported / sizeof *unsupported; i++) {
        memcpy(snapshot + 4, &unsupported[i], sizeof unsupported[i]);
        assert(!RtlLoadSnapshotFromMemory(snapshot,size));
    }
    /* Pre-v11 snapshots lack required DSP timing state and are rejected. */
    for(uint32_t version=6;version<=7;version++) {
        uint32_t header[2]={RTL_SAV_MAGIC,version};
        MemorySli out={{&memory_sli_func},snapshot,1024*1024,0,true,false};
        memory_sli_func(&out.base,header,sizeof(header));
        snes_saveload_set_version(version);
        cpu_saveload(&cpu,&out.base); apu_saveload(&apu,&out.base);
        unsigned char old_dma[216]={0}, old_tail[40]={0};
        memcpy(old_dma,dma.channel,208); memcpy(old_dma+208,&dma.dmaTimer,4);
        old_dma[212]=dma.dmaBusy;
        memory_sli_func(&out.base,old_dma,sizeof(old_dma));
        ppu_saveload(&ppu,&out.base); cart_saveload(&cart,&out.base);
        memory_sli_func(&out.base,old_tail,sizeof(old_tail));
        memory_sli_func(&out.base,ram,sizeof(ram)); memory_sli_func(&out.base,&machine.ramAdr,4);
        if(version==7) {
            memory_sli_func(&out.base,&machine.joypadStrobe,sizeof(machine.joypadStrobe));
            memory_sli_func(&out.base,&machine.joypad1Index,sizeof(machine.joypad1Index));
            memory_sli_func(&out.base,&machine.joypad2Index,sizeof(machine.joypad2Index));
            memory_sli_func(&out.base,&machine.joypad1Latched,sizeof(machine.joypad1Latched));
            memory_sli_func(&out.base,&machine.joypad2Latched,sizeof(machine.joypad2Latched));
        }
        assert(!RtlLoadSnapshotFromMemory(snapshot,out.position));
        const Cpu saved_cpu=cpu; const Dma saved_dma=dma; const Snes saved_snes=machine;
        assert(!RtlLoadSnapshotFromMemory(snapshot,out.position-1));
        assert(!memcmp(&cpu,&saved_cpu,sizeof(cpu)) && !memcmp(&dma,&saved_dma,sizeof(dma)));
        assert(!memcmp(&machine,&saved_snes,sizeof(machine)));
    }
    /* Guarded file/memory input continues to share integrity validation. */
    RtlGameInfo guarded=game; guarded.snapshot_guard_identity=guard_identity;
    g_rtl_game_info=&guarded;
    size=RtlSaveSnapshotToMemory(snapshot,1024*1024); assert(size);
    snapshot[size-1]^=1; unsigned before_resets=audio_resets;
    assert(!RtlLoadSnapshotFromMemory(snapshot,size)); assert(audio_resets==before_resets);
    snapshot[size-1]^=1; assert(RtlLoadSnapshotFromMemory(snapshot,size));
    FILE *file=fopen("valid.sav","wb"); assert(file);
    assert(fwrite(snapshot,1,size,file)==size && !fclose(file));
    assert(RtlLoadSnapshot("valid.sav"));
    /* The rewind ring's local envelope (no CRC): same length, round-trips
     * through the local loader, and is refused, untouched, by the loaders that
     * files and peers use. A CRC-checked snapshot still loads locally. */
    assert(RtlLoadSessionSnapshotFromMemory(snapshot,size));
    const uint16_t saved_a=cpu.a;
    size_t local=RtlSaveSessionSnapshotToMemory(snapshot,1024*1024);
    assert(local==size);
    cpu.a=0x4321;
    assert(!RtlLoadSnapshotFromMemory(snapshot,local) && cpu.a==0x4321);
    file=fopen("local.sav","wb"); assert(file);
    assert(fwrite(snapshot,1,local,file)==local && !fclose(file));
    assert(!RtlLoadSnapshot("local.sav") && cpu.a==0x4321);
    assert(RtlLoadSessionSnapshotFromMemory(snapshot,local) && cpu.a==saved_a);
    snapshot[16]^=1;   /* first identity byte */
    cpu.a=0x4321; assert(!RtlLoadSessionSnapshotFromMemory(snapshot,local) && cpu.a==0x4321);
    /* Rollback blobs (guest blob, title execution chunk, residue): the ring's
     * Local pair writes the guest blob with the local envelope and nothing
     * else differs. RtlRollbackLoadFromMemory -- the loader a peer's pause
     * state goes through -- refuses one before the guest, the execution chunk
     * or the residue is touched; the local loader round-trips it, and still
     * loads a CRC-carrying blob and checks that CRC. */
    RtlGameInfo rollback=guarded;
    rollback.exec_state_save=exec_save; rollback.exec_state_load=exec_load;
    g_rtl_game_info=&rollback;
    cpu.a=0x2468; snes_frame_counter=300; exec_position=0x55; host_extra=17;
    unsigned char *ring=malloc(1024*1024); assert(ring);
    size_t wire=RtlRollbackSaveToMemory(snapshot,1024*1024);
    size_t kept=RtlRollbackSaveToMemoryLocal(ring,1024*1024);
    assert(wire && kept==wire && !s_rollback_save);
    const size_t guest=wire-sizeof(RtlRollbackResidue)-sizeof(uint32_t)-3;
    assert(guest>SNES_SNAPSHOT_GUARD_OVERHEAD);
    assert(!memcmp(snapshot,"RSGUARD\1",8) && !memcmp(ring,"RSGUARD\2",8));
    assert(!memcmp(snapshot+8,ring+8,guest-4-8));            /* header + payload */
    assert(!memcmp(ring+guest-4,"\0\0\0\0",4));               /* no CRC */
    assert(!memcmp(snapshot+guest,ring+guest,wire-guest));   /* exec + residue */
    const uint32_t generation=s_state_generation;
    const uint64_t loads=load_sequence;
    const unsigned applies=residue_applies, execs=exec_loads, extras=extra_loads;
    cpu.a=0x1357; snes_frame_counter=900; exec_position=0x99;
    assert(!RtlRollbackLoadFromMemory(ring,kept));
    assert(cpu.a==0x1357 && snes_frame_counter==900 && exec_position==0x99);
    assert(residue_applies==applies && exec_loads==execs && extra_loads==extras);
    assert(load_sequence==loads && s_state_generation==generation && !s_rollback_load);
    ring[7]=1;   /* claiming a CRC it never had does not get it past either */
    assert(!RtlRollbackLoadFromMemory(ring,kept) && !RtlRollbackLoadFromMemoryLocal(ring,kept));
    assert(cpu.a==0x1357 && residue_applies==applies && exec_loads==execs);
    ring[7]=2;
    assert(RtlRollbackLoadFromMemoryLocal(ring,kept));
    assert(cpu.a==0x2468 && snes_frame_counter==300 && exec_position==0x55);
    assert(residue_applies==applies+1 && exec_loads==execs+1 && extra_loads==extras+1);
    assert(load_sequence==loads+1 && s_state_generation==generation && !s_rollback_load);
    cpu.a=0x1357; snes_frame_counter=900; exec_position=0x99;
    assert(RtlRollbackLoadFromMemory(snapshot,wire));
    assert(cpu.a==0x2468 && snes_frame_counter==300 && exec_position==0x55);
    cpu.a=0x1357; snes_frame_counter=900; exec_position=0x99;
    assert(RtlRollbackLoadFromMemoryLocal(snapshot,wire));
    assert(cpu.a==0x2468 && snes_frame_counter==300 && exec_position==0x55);
    assert(residue_applies==applies+3 && exec_loads==execs+3);
    snapshot[guest-1]^=1;   /* the guest blob's CRC */
    cpu.a=0x1357; snes_frame_counter=900; exec_position=0x99;
    assert(!RtlRollbackLoadFromMemory(snapshot,wire) && !RtlRollbackLoadFromMemoryLocal(snapshot,wire));
    assert(cpu.a==0x1357 && snes_frame_counter==900 && exec_position==0x99);
    assert(residue_applies==applies+3 && exec_loads==execs+3);
    /* The bound holds what a rollback save writes. A small title keeps the
     * old allowance exactly; one whose extra chunk overflows it gets its
     * measured blob, counted once and kept until the game changes. */
    rollback.exec_state_bound=exec_bound;
    const size_t small=RtlRollbackSnapshotBound();
    assert(small==(1u<<20)+sizeof(uint32_t)+sizeof(RtlRollbackResidue)+3);
    RtlGameInfo big=rollback;
    big.state_save_extra=save_big; big.state_load_extra=load_big; big.snapshot_preflight=NULL;
    g_rtl_game_info=&big;
    big_extra[0]=0xA5; big_extra[sizeof(big_extra)-1]=0x5A;
    const size_t bound=RtlRollbackSnapshotBound();
    assert(big_saves==1 && !s_rollback_save && bound>small);
    unsigned char *blob=malloc(bound); assert(blob);
    assert(!RtlRollbackSaveToMemoryLocal(blob,small));   /* the old allowance */
    cpu.a=0x2468; snes_frame_counter=300; exec_position=0x55;
    const size_t big_len=RtlRollbackSaveToMemoryLocal(blob,bound);
    assert(big_len==bound && !s_rollback_save);
    memset(big_extra,0,sizeof(big_extra));
    cpu.a=0x1357; snes_frame_counter=900; exec_position=0x99;
    assert(RtlRollbackLoadFromMemoryLocal(blob,big_len) && !s_rollback_load);
    assert(cpu.a==0x2468 && snes_frame_counter==300 && exec_position==0x55);
    assert(big_extra[0]==0xA5 && big_extra[sizeof(big_extra)-1]==0x5A && residue_applies==applies+4);
    const unsigned saves=big_saves;
    assert(RtlRollbackSnapshotBound()==bound && big_saves==saves);
    g_rtl_game_info=&rollback;
    assert(RtlRollbackSnapshotBound()==small);
    free(blob); free(ring); free(snapshot); return 0;
}
