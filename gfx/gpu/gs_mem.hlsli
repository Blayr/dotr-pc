// gs_mem.hlsli - GS local memory on the GPU: the same page/block/column layouts as gs_mem.c, over a 4 MB
// byte-address buffer of 32-bit words. Word, halfword, byte and nibble indices as gs_addr32/16/8/4 return them.

#define PSMCT32  0x00
#define PSMCT24  0x01
#define PSMCT16  0x02
#define PSMCT16S 0x0A
#define PSMT8    0x13
#define PSMT4    0x14
#define PSMT8H   0x1B
#define PSMT4HL  0x24
#define PSMT4HH  0x2C
#define PSMZ32   0x30
#define PSMZ24   0x31
#define PSMZ16   0x32
#define PSMZ16S  0x3A

// The page/block/column swizzles as bit arithmetic: each table of gs_mem.c (blk32, blk16, blk16s, col32, col16,
// col8, col4) is XOR-linear in its index bits, so a few shifts give the same entry (checked against every entry).
// No lookups: the tables were constant-buffer loads, two per address, in front of every texel and frame access.
uint blk32_of(uint bx, uint by)  { return (bx & 1) | ((bx & 2) << 1) | ((bx & 4) << 2) | ((by & 1) << 1) | ((by & 2) << 2); }
uint blk16_of(uint bx, uint by)  { return ((bx & 1) << 1) | ((bx & 2) << 2) | (by & 1) | ((by & 2) << 1) | ((by & 4) << 2); }
uint blk16s_of(uint bx, uint by) { return ((bx & 1) << 1) | ((bx & 2) << 3) | (by & 1) | ((by & 2) << 2) | (by & 4); }
uint col32_of(uint x, uint y)    { return (x & 1) | ((x & 2) << 1) | ((x & 4) << 1) | ((y & 1) << 1) | ((y & 2) << 3) | ((y & 4) << 3); }
uint col16_of(uint x, uint y)    { return ((x & 1) << 1) | ((x & 2) << 2) | ((x & 4) << 2) | ((x & 8) >> 3) | ((y & 1) << 2) | ((y & 2) << 4) | ((y & 4) << 4); }
uint col8_of(uint x, uint y, uint odd)   // x 0-15, y 0-3; odd: the column's parity
{
    return (((x & 1) << 2) | ((x & 2) << 3) | ((x & 8) >> 2) | ((y & 1) << 3)) ^ ((x & 4) << 3) ^ ((y & 2) ? 33u : 0u) ^ (odd ? 32u : 0u);
}
uint col4_of(uint x, uint y, uint odd)   // x 0-31, y 0-3
{
    return (((x & 1) << 3) | ((x & 2) << 4) | ((x & 8) >> 2) | ((x & 16) >> 2) | ((y & 1) << 4)) ^ ((x & 4) << 4) ^ ((y & 2) ? 65u : 0u) ^ (odd ? 64u : 0u);
}

uint gs_block(uint bp, uint page, uint b) { return (bp + page * 32u + b) & 0x3FFFu; }

uint gs_addr32(uint bp, uint bw, uint x, uint y)
{
    uint page = (y >> 5) * bw + (x >> 6);
    uint b = blk32_of((x >> 3) & 7, (y >> 3) & 3);
    return gs_block(bp, page, b) * 64u + col32_of(x & 7, y & 7);
}

uint gs_addr32z(uint bp, uint bw, uint x, uint y)
{
    uint page = (y >> 5) * bw + (x >> 6);
    uint b = blk32_of((x >> 3) & 7, (y >> 3) & 3) ^ 24u;
    return gs_block(bp, page, b) * 64u + col32_of(x & 7, y & 7);
}

// 16-bit formats: swz picks the block order (0 = CT16, 1 = CT16S), xr flips the z layouts
uint gs_addr16x(uint bp, uint bw, uint x, uint y, uint swz, uint xr)
{
    uint page = (y >> 6) * bw + (x >> 6);
    uint bx = (x >> 4) & 3, by = (y >> 3) & 7;
    uint b = (swz ? blk16s_of(bx, by) : blk16_of(bx, by)) ^ xr;
    return gs_block(bp, page, b) * 128u + col16_of(x & 15, y & 7);
}

uint gs_addr8(uint bp, uint bw, uint x, uint y)
{
    uint page = (y >> 6) * (bw >> 1) + (x >> 7);
    uint b = blk32_of((x >> 4) & 7, (y >> 4) & 3);
    uint c = (y >> 2) & 3;
    uint o = col8_of(x & 15, y & 3, c & 1);
    return gs_block(bp, page, b) * 256u + c * 64u + o;
}

uint gs_addr4(uint bp, uint bw, uint x, uint y)
{
    uint page = (y >> 7) * (bw >> 1) + (x >> 7);
    uint b = blk16_of((x >> 5) & 3, (y >> 4) & 7);
    uint c = (y >> 2) & 3;
    uint o = col4_of(x & 31, y & 3, c & 1);
    return gs_block(bp, page, b) * 512u + c * 128u + o;
}

// Where a pixel lives: the word, the bit shift of the pixel inside it and its bit mask.
void gs_locate(uint psm, uint bp, uint bw, uint x, uint y, out uint word, out uint shift, out uint mask)
{
    uint a;
    shift = 0; mask = 0xFFFFFFFFu;
    switch (psm) {
    case PSMZ32: case PSMZ24:
        word = gs_addr32z(bp, bw, x, y);
        if (psm == PSMZ24) mask = 0xFFFFFFu;
        break;
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S:
        a = gs_addr16x(bp, bw, x, y, (psm & 8) ? 1u : 0u, (psm & 0x30) == 0x30 ? 24u : 0u);
        word = a >> 1; shift = (a & 1) * 16; mask = 0xFFFFu;
        break;
    case PSMT8:
        a = gs_addr8(bp, bw, x, y);
        word = a >> 2; shift = (a & 3) * 8; mask = 0xFFu;
        break;
    case PSMT4:
        a = gs_addr4(bp, bw, x, y);
        word = a >> 3; shift = (a & 7) * 4; mask = 0xFu;
        break;
    case PSMT8H:  word = gs_addr32(bp, bw, x, y); shift = 24; mask = 0xFFu; break;
    case PSMT4HL: word = gs_addr32(bp, bw, x, y); shift = 24; mask = 0xFu; break;
    case PSMT4HH: word = gs_addr32(bp, bw, x, y); shift = 28; mask = 0xFu; break;
    case PSMCT24: word = gs_addr32(bp, bw, x, y); mask = 0xFFFFFFu; break;
    default:      word = gs_addr32(bp, bw, x, y); break;
    }
}
