#define REP_OPS(size, CNT_REG, SRC_REG, DEST_REG)                                                                 \
    static int opREP_INSB_##size(UNUSED(uint32_t fetchdat))                                                       \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64 = 0x00000000;                                                                                      \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint8_t temp;                                                                                         \
                                                                                                                  \
            check_io_perm(DX, 1);                                                                                 \
                                                                                                                  \
            SEG_CHECK_WRITE(&cpu_state.seg_es);                                                                   \
            CHECK_WRITE(&cpu_state.seg_es, DEST_REG, DEST_REG);                                                   \
            high_page = 0;                                                                                        \
            do_mmut_wb(es, DEST_REG, &addr64);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
                                                                                                                  \
            const uint32_t dr6 = dr[6];                                                                           \
            const int      tr  = trap;                                                                            \
            temp = inb(DX);                                                                                       \
            writememb_n(es, DEST_REG, addr64, temp);                                                              \
            if (cpu_state.abrt) {                                                                                 \
                /* The store faulted, so the instruction did not execute and its port                             \
                   read takes no I/O breakpoint trap (Intel 1999 vol. 3 p. 15-9). */                              \
                dr[6] = dr6;                                                                                      \
                trap  = tr;                                                                                       \
                return 1;                                                                                         \
            }                                                                                                     \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG--;                                                                                       \
            else                                                                                                  \
                DEST_REG++;                                                                                       \
            CNT_REG--;                                                                                            \
            cycles -= 15;                                                                                         \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += 15;                                                                                   \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_INSW_##size(UNUSED(uint32_t fetchdat))                                                       \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64a[0] = addr64a[1] = 0x00000000;                                                                     \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint16_t temp;                                                                                        \
                                                                                                                  \
            check_io_perm(DX, 2);                                                                                 \
                                                                                                                  \
            SEG_CHECK_WRITE(&cpu_state.seg_es);                                                                   \
            CHECK_WRITE(&cpu_state.seg_es, DEST_REG, DEST_REG + 1UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_ww(es, DEST_REG, addr64a);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
                                                                                                                  \
            const uint32_t dr6 = dr[6];                                                                           \
            const int      tr  = trap;                                                                            \
            temp = inw(DX);                                                                                       \
            writememw_n(es, DEST_REG, addr64a, temp);                                                             \
            if (cpu_state.abrt) {                                                                                 \
                /* The store faulted, so the instruction did not execute and its port                             \
                   read takes no I/O breakpoint trap (Intel 1999 vol. 3 p. 15-9). */                              \
                dr[6] = dr6;                                                                                      \
                trap  = tr;                                                                                       \
                return 1;                                                                                         \
            }                                                                                                     \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 2;                                                                                    \
            else                                                                                                  \
                DEST_REG += 2;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= IO_STR_CYCLES(DX, 15);                                                                      \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += IO_STR_CYCLES(DX, 15);                                                                \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_INSL_##size(UNUSED(uint32_t fetchdat))                                                       \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64a[0] = addr64a[1] = addr64a[2] = addr64a[3] = 0x00000000;                                           \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint32_t temp;                                                                                        \
                                                                                                                  \
            check_io_perm(DX, 4);                                                                                 \
                                                                                                                  \
            SEG_CHECK_WRITE(&cpu_state.seg_es);                                                                   \
            CHECK_WRITE(&cpu_state.seg_es, DEST_REG, DEST_REG + 3UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_wl(es, DEST_REG, addr64a);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
                                                                                                                  \
            const uint32_t dr6 = dr[6];                                                                           \
            const int      tr  = trap;                                                                            \
            temp = inl(DX);                                                                                       \
            writememl_n(es, DEST_REG, addr64a, temp);                                                             \
            if (cpu_state.abrt) {                                                                                 \
                /* The store faulted, so the instruction did not execute and its port                             \
                   read takes no I/O breakpoint trap (Intel 1999 vol. 3 p. 15-9). */                              \
                dr[6] = dr6;                                                                                      \
                trap  = tr;                                                                                       \
                return 1;                                                                                         \
            }                                                                                                     \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 4;                                                                                    \
            else                                                                                                  \
                DEST_REG += 4;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= IO_STR_CYCLES(DX, 15);                                                                      \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += IO_STR_CYCLES(DX, 15);                                                                \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, reads, 0, writes, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
                                                                                                                  \
    static int opREP_OUTSB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64 = 0x00000000;                                                                                      \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint8_t temp;                                                                                         \
                                                                                                                  \
            SEG_CHECK_READ(cpu_state.ea_seg);                                                                     \
            CHECK_READ(cpu_state.ea_seg, SRC_REG, SRC_REG);                                                       \
            high_page = 0;                                                                                        \
            do_mmut_rb(cpu_state.ea_seg->base, SRC_REG, &addr64);                                                 \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            check_io_perm(DX, 1);                                                                                 \
                                                                                                                  \
            temp = readmemb_n(cpu_state.ea_seg->base, SRC_REG, addr64);                                           \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            outb(DX, temp);                                                                                       \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG--;                                                                                        \
            else                                                                                                  \
                SRC_REG++;                                                                                        \
            CNT_REG--;                                                                                            \
            cycles -= 14;                                                                                         \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += 14;                                                                                   \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_OUTSW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64a[0] = addr64a[1] = 0x00000000;                                                                     \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint16_t temp;                                                                                        \
                                                                                                                  \
            SEG_CHECK_READ(cpu_state.ea_seg);                                                                     \
            CHECK_READ(cpu_state.ea_seg, SRC_REG, SRC_REG + 1UL);                                                 \
            high_page = 0;                                                                                        \
            do_mmut_rw(cpu_state.ea_seg->base, SRC_REG, addr64a);                                                 \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            check_io_perm(DX, 2);                                                                                 \
                                                                                                                  \
            temp = readmemw_n(cpu_state.ea_seg->base, SRC_REG, addr64a);                                          \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            outw(DX, temp);                                                                                       \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG -= 2;                                                                                     \
            else                                                                                                  \
                SRC_REG += 2;                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= IO_STR_CYCLES(DX, 14);                                                                      \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += IO_STR_CYCLES(DX, 14);                                                                \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_OUTSL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
                                                                                                                  \
        addr64a[0] = addr64a[1] = addr64a[2] = addr64a[3] = 0x00000000;                                           \
                                                                                                                  \
        if (CNT_REG > 0) {                                                                                        \
            uint32_t temp;                                                                                        \
                                                                                                                  \
            SEG_CHECK_READ(cpu_state.ea_seg);                                                                     \
            CHECK_READ(cpu_state.ea_seg, SRC_REG, SRC_REG + 3UL);                                                 \
            high_page = 0;                                                                                        \
            do_mmut_rl(cpu_state.ea_seg->base, SRC_REG, addr64a);                                                 \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            check_io_perm(DX, 4);                                                                                 \
                                                                                                                  \
            temp = readmeml_n(cpu_state.ea_seg->base, SRC_REG, addr64a);                                          \
            if (cpu_state.abrt)                                                                                   \
                return 1;                                                                                         \
            outl(DX, temp);                                                                                       \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG -= 4;                                                                                     \
            else                                                                                                  \
                SRC_REG += 4;                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= IO_STR_CYCLES(DX, 14);                                                                      \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += IO_STR_CYCLES(DX, 14);                                                                \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, reads, 0, writes, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
                                                                                                                  \
    static int opREP_MOVSB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        addr64 = addr64_2 = 0x00000000;                                                                           \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            uint8_t temp;                                                                                         \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG);                                                   \
            high_page = 0;                                                                                        \
            do_mmut_rb(cpu_state.ea_seg->base, SRC_REG, &addr64);                                                 \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG);                                               \
            high_page = 0;                                                                                        \
            do_mmut_wb(es, DEST_REG, &addr64_2);                                                                  \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmemb_n(cpu_state.ea_seg->base, SRC_REG, addr64);                                           \
            writememb_n(es, DEST_REG, addr64_2, temp);                                                            \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG--;                                                                                       \
                SRC_REG--;                                                                                        \
            } else {                                                                                              \
                DEST_REG++;                                                                                       \
                SRC_REG++;                                                                                        \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= RMOV(CNT_REG);                                                                              \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += RMOV(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_MOVSW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        addr64a[0] = addr64a[1] = 0x00000000;                                                                     \
        addr64a_2[0] = addr64a_2[1] = 0x00000000;                                                                 \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            uint16_t temp;                                                                                        \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 1UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_rw(cpu_state.ea_seg->base, SRC_REG, addr64a);                                                 \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 1UL);                                         \
            high_page = 0;                                                                                        \
            do_mmut_ww(es, DEST_REG, addr64a_2);                                                                  \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmemw_n(cpu_state.ea_seg->base, SRC_REG, addr64a);                                          \
            writememw_n(es, DEST_REG, addr64a_2, temp);                                                           \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG -= 2;                                                                                    \
                SRC_REG -= 2;                                                                                     \
            } else {                                                                                              \
                DEST_REG += 2;                                                                                    \
                SRC_REG += 2;                                                                                     \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= RMOV(CNT_REG);                                                                              \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += RMOV(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_MOVSL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, writes = 0, total_cycles = 0;                                                              \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        addr64a[0] = addr64a[1] = addr64a[2] = addr64a[3] = 0x00000000;                                           \
        addr64a_2[0] = addr64a_2[1] = addr64a_2[2] = addr64a_2[3] = 0x00000000;                                   \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            uint32_t temp;                                                                                        \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 3UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_rl(cpu_state.ea_seg->base, SRC_REG, addr64a);                                                 \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 3UL);                                         \
            high_page = 0;                                                                                        \
            do_mmut_wl(es, DEST_REG, addr64a_2);                                                                  \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmeml_n(cpu_state.ea_seg->base, SRC_REG, addr64a);                                          \
            writememl_n(es, DEST_REG, addr64a_2, temp);                                                           \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG -= 4;                                                                                    \
                SRC_REG -= 4;                                                                                     \
            } else {                                                                                              \
                DEST_REG += 4;                                                                                    \
                SRC_REG += 4;                                                                                     \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= RMOV(CNT_REG);                                                                              \
            reads++;                                                                                              \
            writes++;                                                                                             \
            total_cycles += RMOV(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, writes, 0, 0);                                                \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
                                                                                                                  \
    static int opREP_STOSB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int writes = 0, total_cycles = 0;                                                                         \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG);                                               \
            writememb(es, DEST_REG, AL);                                                                          \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG--;                                                                                       \
            else                                                                                                  \
                DEST_REG++;                                                                                       \
            CNT_REG--;                                                                                            \
            cycles -= RSTS(CNT_REG);                                                                              \
            writes++;                                                                                             \
            total_cycles += RSTS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, 0, writes, 0, 0);                                                    \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_STOSW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int writes = 0, total_cycles = 0;                                                                         \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 1UL);                                         \
            writememw(es, DEST_REG, AX);                                                                          \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 2;                                                                                    \
            else                                                                                                  \
                DEST_REG += 2;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= RSTS(CNT_REG);                                                                              \
            writes++;                                                                                             \
            total_cycles += RSTS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, 0, writes, 0, 0);                                                    \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_STOSL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int writes = 0, total_cycles = 0;                                                                         \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
                                                                                                                  \
            SEG_CHECK_WRITE_REP(&cpu_state.seg_es);                                                               \
            CHECK_WRITE_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 3UL);                                         \
            writememl(es, DEST_REG, EAX);                                                                         \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 4;                                                                                    \
            else                                                                                                  \
                DEST_REG += 4;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= RSTS(CNT_REG);                                                                              \
            writes++;                                                                                             \
            total_cycles += RSTS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, 0, 0, writes, 0);                                                    \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
                                                                                                                  \
    static int opREP_LODSB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, total_cycles = 0;                                                                          \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG);                                                   \
            uint8_t new_AL = readmemb(cpu_state.ea_seg->base, SRC_REG);                                           \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            AL = new_AL; total_cycles += RDRAM(SRC_REG); CLOCK_CYCLES(RDRAM(SRC_REG));                                                                                          \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG--;                                                                                        \
            else                                                                                                  \
                SRC_REG++;                                                                                        \
            CNT_REG--;                                                                                            \
            cycles -= RLDS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RLDS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_LODSW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, total_cycles = 0;                                                                          \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 1UL);                                             \
            uint16_t new_AX = readmemw(cpu_state.ea_seg->base, SRC_REG);                                          \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            AX = new_AX; total_cycles += RDRAM(SRC_REG); CLOCK_CYCLES(RDRAM(SRC_REG));                                                                                          \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG -= 2;                                                                                     \
            else                                                                                                  \
                SRC_REG += 2;                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= RLDS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RLDS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_LODSL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, total_cycles = 0;                                                                          \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        while (CNT_REG > 0) {                                                                                     \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 3UL);                                             \
            uint32_t new_EAX = readmeml(cpu_state.ea_seg->base, SRC_REG);                                         \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            EAX = new_EAX; total_cycles += RDRAM(SRC_REG); CLOCK_CYCLES(RDRAM(SRC_REG));                                                                                        \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG)                                                                         \
                SRC_REG -= 4;                                                                                     \
            else                                                                                                  \
                SRC_REG += 4;                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= RLDS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RLDS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, reads, 0, 0, 0);                                                     \
        if (CNT_REG > 0) {                                                                                        \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }

/* Elements from offset off of readable segment s (stepping up) that pass
   segment checks, stay inside limit_low..limit_high and one 4KB page, and
   do not wrap off past mask; 0 if the first element cannot take the fast path. */
static __inline uint32_t
rep_read_room_up(const x86seg *s, uint32_t off, uint32_t mask, int shift)
{
#ifdef USE_GDBSTUB
    (void) s;
    (void) off;
    (void) mask;
    (void) shift;
    return 0;
#else
    const int      np   = (msw & 1) && !(cpu_state.eflags & VM_FLAG);
    const uint32_t size = 1u << shift;
    const uint64_t last = (uint64_t) off + size - 1;
    const uint32_t pos  = (s->base + off) & 0xfffu;
    uint64_t       lim;
    uint64_t       page;

    if ((s->base == 0xffffffffu) || (np && (!(s->access & 0x80) || ((s->access & 10) == 8))))
        return 0;
    if ((last > mask) || (off < s->limit_low) || (last > s->limit_high) || ((pos + size - 1) > 0xfffu))
        return 0;
    lim  = (((s->limit_high < mask) ? (uint64_t) s->limit_high : (uint64_t) mask) - last) >> shift;
    page = (0xfffu - (pos + size - 1)) >> shift;
    return (uint32_t) (((lim < page) ? lim : page) + 1);
#endif
}

#define REP_OPS_CMPS_SCAS(size, CNT_REG, SRC_REG, DEST_REG, FV, OFF_MASK)                                         \
    static int opREP_CMPSB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int       reads = 0, total_cycles = 0, tempz;                                                             \
        const int elem_cycles = is486 ? 7 : 9;                                                                    \
        int       cycles_end  = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                               \
        addr64 = addr64_2 = 0x00000000;                                                                           \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
                                                                                                                  \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            uint8_t temp, temp2;                                                                                  \
                                                                                                                  \
            /* Direct single-page RAM fast path (DF=0, no traps/DR/held/SMI) */                                   \
            if (!trap && !cpu_dr_armed && !mem_held_num && !smi_line && !cpu_state.abrt &&                        \
                !(cpu_state.flags & D_FLAG) && (cycles >= cycles_end)) {                                          \
                const uint32_t dst_room = rep_read_room_up(&cpu_state.seg_es, DEST_REG, OFF_MASK, 0);             \
                const uint32_t src_room = dst_room ? rep_read_room_up(cpu_state.ea_seg, SRC_REG, OFF_MASK, 0) : 0; \
                if (src_room) {                                                                                   \
                    const uint32_t dst_lin = es + DEST_REG;                                                       \
                    const uint32_t src_lin = cpu_state.ea_seg->base + SRC_REG;                                    \
                    const uintptr_t dst_e  = readlookup2[dst_lin >> 12];                                          \
                    uintptr_t       src_e  = readlookup2[(src_lin >> 12) | 1048576];                              \
                    if (src_e == (uintptr_t) LOOKUP_INV)                                                          \
                        src_e = readlookup2[src_lin >> 12];                                                       \
                    if ((dst_e != (uintptr_t) LOOKUP_INV) && (src_e != (uintptr_t) LOOKUP_INV)) {                 \
                        const uint32_t max_cyc = (uint32_t) (cycles - cycles_end) / (uint32_t) elem_cycles + 1u;  \
                        uint32_t       n       = CNT_REG;                                                         \
                        if (dst_room < n)                                                                         \
                            n = dst_room;                                                                         \
                        if (src_room < n)                                                                         \
                            n = src_room;                                                                         \
                        if (max_cyc < n)                                                                          \
                            n = max_cyc;                                                                          \
                        const uint8_t *dp = (const uint8_t *) (dst_e + (uintptr_t) dst_lin);                      \
                        const uint8_t *sp = (const uint8_t *) (src_e + (uintptr_t) src_lin);                      \
                        uint32_t       k  = 0;                                                                    \
                        if (FV) {                                                                                 \
                            if (memcmp(sp, dp, n) == 0) {                                                         \
                                k = n;                                                                            \
                                setsub8(sp[n - 1], dp[n - 1]);                                                    \
                            } else {                                                                              \
                                while (sp[k] == dp[k])                                                            \
                                    k++;                                                                          \
                                setsub8(sp[k], dp[k]);                                                            \
                                k++;                                                                              \
                                tempz = 0;                                                                        \
                            }                                                                                     \
                        } else {                                                                                  \
                            while (k < n) {                                                                       \
                                const uint8_t d = dp[k];                                                          \
                                const uint8_t s = sp[k];                                                          \
                                k++;                                                                              \
                                if (s == d) {                                                                     \
                                    setsub8(s, d);                                                                \
                                    tempz = 1;                                                                    \
                                    break;                                                                        \
                                }                                                                                 \
                            }                                                                                     \
                            if (tempz == 0)                                                                       \
                                setsub8(sp[k - 1], dp[k - 1]);                                                    \
                        }                                                                                         \
                        DEST_REG += k;                                                                            \
                        SRC_REG  += k;                                                                            \
                        CNT_REG  -= k;                                                                            \
                        cycles       -= (int) k * elem_cycles;                                                    \
                        reads        += (int) k * 2;                                                              \
                        total_cycles += (int) k * elem_cycles;                                                    \
                        if ((cycles < cycles_end) || smi_line)                                                    \
                            break;                                                                                \
                        continue;                                                                                 \
                    }                                                                                             \
                }                                                                                                 \
            }                                                                                                     \
                                                                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.seg_es.access & 10) == 8)) {            \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG);                                                \
            high_page = 0;                                                                                        \
            do_mmut_rb(es, DEST_REG, &addr64);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.ea_seg->access & 10) == 8)) {           \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG);                                                   \
            high_page = 0;                                                                                        \
            do_mmut_rb2(cpu_state.ea_seg->base, SRC_REG, &addr64_2);                                              \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmemb_n(es, DEST_REG, addr64);                                                              \
            is_compare = 1;                                                                                       \
            temp2 = readmemb_n2(cpu_state.ea_seg->base, SRC_REG, addr64_2);                                       \
            is_compare = 0;                                                                                       \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG--;                                                                                       \
                SRC_REG--;                                                                                        \
            } else {                                                                                              \
                DEST_REG++;                                                                                       \
                SRC_REG++;                                                                                        \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= elem_cycles;                                                                                \
            reads += 2;                                                                                           \
            total_cycles += elem_cycles;                                                                          \
            setsub8(temp2, temp);                                                                                 \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_CMPSW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int       reads = 0, total_cycles = 0, tempz;                                                             \
        const int elem_cycles = is486 ? 7 : 9;                                                                    \
        int       cycles_end  = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                               \
        addr64a[0] = addr64a[1] = 0x00000000;                                                                     \
        addr64a_2[0] = addr64a_2[1] = 0x00000000;                                                                 \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
                                                                                                                  \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            uint16_t temp, temp2;                                                                                 \
                                                                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.seg_es.access & 10) == 8)) {            \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 1UL);                                          \
            high_page = 0;                                                                                        \
            do_mmut_rw(es, DEST_REG, addr64a);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.ea_seg->access & 10) == 8)) {           \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 1UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_rw2(cpu_state.ea_seg->base, SRC_REG, addr64a_2);                                              \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmemw_n(es, DEST_REG, addr64a);                                                             \
            is_compare = 1;                                                                                       \
            temp2 = readmemw_n2(cpu_state.ea_seg->base, SRC_REG, addr64a_2);                                      \
            is_compare = 0;                                                                                       \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG -= 2;                                                                                    \
                SRC_REG -= 2;                                                                                     \
            } else {                                                                                              \
                DEST_REG += 2;                                                                                    \
                SRC_REG += 2;                                                                                     \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= elem_cycles;                                                                                \
            reads += 2;                                                                                           \
            total_cycles += elem_cycles;                                                                          \
            setsub16(temp2, temp);                                                                                \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_CMPSL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int       reads = 0, total_cycles = 0, tempz;                                                             \
        const int elem_cycles = is486 ? 7 : 9;                                                                    \
        int       cycles_end  = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                               \
        addr64a[0] = addr64a[1] = addr64a[2] = addr64a[3] = 0x00000000;                                           \
        addr64a_2[0] = addr64a_2[1] = addr64a_2[2] = addr64a_2[3] = 0x00000000;                                   \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
                                                                                                                  \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            uint32_t temp, temp2;                                                                                 \
                                                                                                                  \
            /* Direct single-page RAM fast path (aligned, DF=0, no traps/DR/held/SMI) */                          \
            if (!trap && !cpu_dr_armed && !mem_held_num && !smi_line && !cpu_state.abrt &&                        \
                !(cpu_state.flags & D_FLAG) && (cycles >= cycles_end)) {                                          \
                const uint32_t dst_lin = es + DEST_REG;                                                           \
                const uint32_t src_lin = cpu_state.ea_seg->base + SRC_REG;                                        \
                if (!((dst_lin | src_lin) & 3u)) {                                                                \
                    const uint32_t dst_room = rep_read_room_up(&cpu_state.seg_es, DEST_REG, OFF_MASK, 2);         \
                    const uint32_t src_room = dst_room ? rep_read_room_up(cpu_state.ea_seg, SRC_REG, OFF_MASK, 2) : 0; \
                    if (src_room) {                                                                               \
                        const uintptr_t dst_e = readlookup2[dst_lin >> 12];                                       \
                        uintptr_t       src_e = readlookup2[(src_lin >> 12) | 1048576];                           \
                        if (src_e == (uintptr_t) LOOKUP_INV)                                                      \
                            src_e = readlookup2[src_lin >> 12];                                                   \
                        if ((dst_e != (uintptr_t) LOOKUP_INV) && (src_e != (uintptr_t) LOOKUP_INV)) {             \
                            const uint32_t max_cyc = (uint32_t) (cycles - cycles_end) / (uint32_t) elem_cycles + 1u; \
                            uint32_t       n       = CNT_REG;                                                     \
                            if (dst_room < n)                                                                     \
                                n = dst_room;                                                                     \
                            if (src_room < n)                                                                     \
                                n = src_room;                                                                     \
                            if (max_cyc < n)                                                                      \
                                n = max_cyc;                                                                      \
                            const uint32_t *dp = (const uint32_t *) (dst_e + (uintptr_t) dst_lin);                \
                            const uint32_t *sp = (const uint32_t *) (src_e + (uintptr_t) src_lin);                \
                            uint32_t        k  = 0;                                                               \
                            while (k < n) {                                                                       \
                                const uint32_t d = dp[k];                                                         \
                                const uint32_t s = sp[k];                                                         \
                                k++;                                                                              \
                                if ((s == d) != FV) {                                                             \
                                    setsub32(s, d);                                                               \
                                    tempz = !FV;                                                                  \
                                    break;                                                                        \
                                }                                                                                 \
                            }                                                                                     \
                            if (tempz == FV)                                                                      \
                                setsub32(sp[k - 1], dp[k - 1]);                                                   \
                            DEST_REG += k * 4;                                                                    \
                            SRC_REG  += k * 4;                                                                    \
                            CNT_REG  -= k;                                                                        \
                            cycles       -= (int) k * elem_cycles;                                                \
                            reads        += (int) k * 2;                                                          \
                            total_cycles += (int) k * elem_cycles;                                                \
                            if ((cycles < cycles_end) || smi_line)                                                \
                                break;                                                                            \
                            continue;                                                                             \
                        }                                                                                         \
                    }                                                                                             \
                }                                                                                                 \
            }                                                                                                     \
                                                                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.seg_es.access & 10) == 8)) {            \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 3UL);                                          \
            high_page = 0;                                                                                        \
            do_mmut_rl(es, DEST_REG, addr64a);                                                                    \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            SEG_CHECK_READ_REP(cpu_state.ea_seg);                                                                 \
            if ((msw & 1) && !(cpu_state.eflags & VM_FLAG) && ((cpu_state.ea_seg->access & 10) == 8)) {           \
                x86gpf("Execute-only (READ)", 0);                                                                 \
                break;                                                                                            \
            }                                                                                                     \
            CHECK_READ_REP(cpu_state.ea_seg, SRC_REG, SRC_REG + 3UL);                                             \
            high_page = 0;                                                                                        \
            do_mmut_rl2(cpu_state.ea_seg->base, SRC_REG, addr64a_2);                                              \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            temp = readmeml_n(es, DEST_REG, addr64a);                                                             \
            is_compare = 1;                                                                                       \
            temp2 = readmeml_n2(cpu_state.ea_seg->base, SRC_REG, addr64a_2);                                      \
            is_compare = 0;                                                                                       \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            if (cpu_state.flags & D_FLAG) {                                                                       \
                DEST_REG -= 4;                                                                                    \
                SRC_REG -= 4;                                                                                     \
            } else {                                                                                              \
                DEST_REG += 4;                                                                                    \
                SRC_REG += 4;                                                                                     \
            }                                                                                                     \
            CNT_REG--;                                                                                            \
            cycles -= elem_cycles;                                                                                \
            reads += 2;                                                                                           \
            total_cycles += elem_cycles;                                                                          \
            setsub32(temp2, temp);                                                                                \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, reads, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
                                                                                                                  \
    static int opREP_SCASB_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int       reads = 0, total_cycles = 0, tempz;                                                             \
        const int elem_cycles = is486 ? 5 : 8;                                                                    \
        int       cycles_end  = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                               \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            /* Direct single-page RAM fast path using memchr (DF=0, no traps/DR/held/SMI) */                      \
            if (!trap && !cpu_dr_armed && !mem_held_num && !smi_line && !cpu_state.abrt &&                        \
                !(cpu_state.flags & D_FLAG) && (cycles >= cycles_end)) {                                          \
                const uint32_t dst_room = rep_read_room_up(&cpu_state.seg_es, DEST_REG, OFF_MASK, 0);             \
                if (dst_room) {                                                                                   \
                    const uint32_t  dst_lin = es + DEST_REG;                                                      \
                    const uintptr_t dst_e   = readlookup2[dst_lin >> 12];                                         \
                    if (dst_e != (uintptr_t) LOOKUP_INV) {                                                        \
                        const uint32_t max_cyc = (uint32_t) (cycles - cycles_end) / (uint32_t) elem_cycles + 1u;  \
                        uint32_t       n       = CNT_REG;                                                         \
                        if (dst_room < n)                                                                         \
                            n = dst_room;                                                                         \
                        if (max_cyc < n)                                                                          \
                            n = max_cyc;                                                                          \
                        const uint8_t *dp = (const uint8_t *) (dst_e + (uintptr_t) dst_lin);                      \
                        uint32_t       k;                                                                         \
                        if (!FV) {                                                                                \
                            const uint8_t *hit = (const uint8_t *) memchr(dp, AL, n);                             \
                            if (hit != NULL) {                                                                    \
                                k     = (uint32_t) (hit - dp) + 1u;                                               \
                                tempz = 1;                                                                        \
                                setsub8(AL, *hit);                                                                \
                            } else {                                                                              \
                                k = n;                                                                            \
                                setsub8(AL, dp[n - 1]);                                                           \
                            }                                                                                     \
                        } else {                                                                                  \
                            k = 0;                                                                                \
                            while (k < n) {                                                                       \
                                const uint8_t d = dp[k];                                                          \
                                k++;                                                                              \
                                if (d != AL) {                                                                    \
                                    setsub8(AL, d);                                                               \
                                    tempz = 0;                                                                    \
                                    break;                                                                        \
                                }                                                                                 \
                            }                                                                                     \
                            if (tempz == 1)                                                                       \
                                setsub8(AL, dp[k - 1]);                                                           \
                        }                                                                                         \
                        DEST_REG += k;                                                                            \
                        CNT_REG  -= k;                                                                            \
                        cycles       -= (int) k * elem_cycles;                                                    \
                        reads        += (int) k;                                                                  \
                        total_cycles += (int) k * elem_cycles;                                                    \
                        if ((cycles < cycles_end) || smi_line)                                                    \
                            break;                                                                                \
                        continue;                                                                                 \
                    }                                                                                             \
                }                                                                                                 \
            }                                                                                                     \
                                                                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG);                                                \
            uint8_t temp = readmemb(es, DEST_REG);                                                                \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            setsub8(AL, temp);                                                                                    \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG--;                                                                                       \
            else                                                                                                  \
                DEST_REG++;                                                                                       \
            CNT_REG--;                                                                                            \
            cycles -= RSCS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RSCS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_SCASW_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, total_cycles = 0, tempz;                                                                   \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 1UL);                                          \
            uint16_t temp = readmemw(es, DEST_REG);                                                               \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            setsub16(AX, temp);                                                                                   \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 2;                                                                                    \
            else                                                                                                  \
                DEST_REG += 2;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= RSCS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RSCS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, reads, 0, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }                                                                                                             \
    static int opREP_SCASL_##size(UNUSED(uint32_t fetchdat))                                                      \
    {                                                                                                             \
        int reads = 0, total_cycles = 0, tempz;                                                                   \
        int cycles_end = cycles - ((is386 && cpu_use_dynarec) ? 1000 : 100);                                      \
        if (trap)                                                                                                 \
            cycles_end = cycles + 1; /*Force the instruction to end after only one iteration when trap flag set*/ \
        tempz = FV;                                                                                               \
        while ((CNT_REG > 0) && (FV == tempz)) {                                                                  \
            SEG_CHECK_READ_REP(&cpu_state.seg_es);                                                                \
            CHECK_READ_REP(&cpu_state.seg_es, DEST_REG, DEST_REG + 3UL);                                          \
            uint32_t temp = readmeml(es, DEST_REG);                                                               \
            if (cpu_state.abrt)                                                                                   \
                break;                                                                                            \
                                                                                                                  \
            setsub32(EAX, temp);                                                                                  \
            tempz = (ZF_SET()) ? 1 : 0;                                                                           \
            if (cpu_state.flags & D_FLAG)                                                                         \
                DEST_REG -= 4;                                                                                    \
            else                                                                                                  \
                DEST_REG += 4;                                                                                    \
            CNT_REG--;                                                                                            \
            cycles -= RSCS(CNT_REG);                                                                              \
            reads++;                                                                                              \
            total_cycles += RSCS(CNT_REG);                                                                        \
            if ((cycles < cycles_end) || smi_line)                                                                \
                break;                                                                                            \
        }                                                                                                         \
        PREFETCH_RUN(total_cycles, 1, -1, 0, reads, 0, 0, 0);                                                     \
        if ((CNT_REG > 0) && (FV == tempz)) {                                                                     \
            CPU_BLOCK_END();                                                                                      \
            cpu_state.pc = cpu_state.oldpc;                                                                       \
            return 1;                                                                                             \
        }                                                                                                         \
        return cpu_state.abrt;                                                                                    \
    }

REP_OPS(a16, CX, SI, DI)
REP_OPS(a32, ECX, ESI, EDI)
REP_OPS_CMPS_SCAS(a16_NE, CX, SI, DI, 0, 0xffffu)
REP_OPS_CMPS_SCAS(a16_E, CX, SI, DI, 1, 0xffffu)
REP_OPS_CMPS_SCAS(a32_NE, ECX, ESI, EDI, 0, 0xffffffffu)
REP_OPS_CMPS_SCAS(a32_E, ECX, ESI, EDI, 1, 0xffffffffu)

static int
opREPNE(uint32_t fetchdat)
{
    fetchdat = fastreadl(cs + cpu_state.pc);
    if (cpu_state.abrt)
        return 1;
    cpu_state.pc++;

    CLOCK_CYCLES(2);
    PREFETCH_PREFIX();
    rep_op = fetchdat & 0xff;
    if (x86_opcodes_REPNE[(fetchdat & 0xff) | cpu_state.op32])
        return x86_opcodes_REPNE[(fetchdat & 0xff) | cpu_state.op32](fetchdat >> 8);
    return x86_opcodes[(fetchdat & 0xff) | cpu_state.op32](fetchdat >> 8);
}
static int
opREPE(uint32_t fetchdat)
{
    fetchdat = fastreadl(cs + cpu_state.pc);
    if (cpu_state.abrt)
        return 1;
    cpu_state.pc++;

    CLOCK_CYCLES(2);
    PREFETCH_PREFIX();
    rep_op = fetchdat & 0xff;
    if (x86_opcodes_REPE[(fetchdat & 0xff) | cpu_state.op32])
        return x86_opcodes_REPE[(fetchdat & 0xff) | cpu_state.op32](fetchdat >> 8);
    return x86_opcodes[(fetchdat & 0xff) | cpu_state.op32](fetchdat >> 8);
}
