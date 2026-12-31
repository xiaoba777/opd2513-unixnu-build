/* SPDX-License-Identifier: MIT */
#include "A840Kit.h"
#define PAGE UINT64_C(4096)
#define ADDRESS UINT64_C(0x0000fffffffff000)

ArmSmmu4KStatus A840KitBuild(const ArmSmmu4KConfig *config,
    const A840KitRange *ranges, size_t range_count, uint64_t *tables,
    size_t capacity, ArmSmmu4KResult *result)
{
    if (!result) return ArmSmmu4KArgument;
    result->root_physical = result->mair = 0;
    result->table_pages = result->leaf_pages = result->start_level = 0;
    result->upper_region = 0;
    if (!config || !ranges || !range_count || !tables || !capacity ||
        capacity > SIZE_MAX / PAGE || range_count > SIZE_MAX / sizeof(*ranges) ||
        config->input_bits < 32 || config->input_bits > 48 ||
        !(config->output_bits == 32 || config->output_bits == 36 || config->output_bits == 40 ||
          config->output_bits == 42 || config->output_bits == 44 || config->output_bits == 48) ||
        !config->leaf_budget || config->leaf_budget > (SIZE_MAX - 1) / 3 ||
        ((uintptr_t)tables & 7)) return ArmSmmu4KArgument;
    if (range_count > config->leaf_budget) return ArmSmmu4KBudget;
    uint64_t input_limit = UINT64_C(1) << config->input_bits;
    uint64_t output_limit = UINT64_C(1) << config->output_bits;
    uint64_t pool_bytes = (uint64_t)capacity * PAGE;
    uint64_t pool = config->table_physical;
    if ((pool & 4095) || pool >= output_limit || pool_bytes > output_limit - pool)
        return ArmSmmu4KBadRange;
    size_t leaves = 0;
    uint64_t previous_end = 0;
    for (size_t i = 0; i < range_count; ++i) {
        const A840KitRange *r = &ranges[i];
        if (!r->bytes || ((r->iova | r->physical | r->bytes) & 4095) ||
            (!(r->permissions & ArmSmmu4KRead) || (r->permissions & ~15u)) || r->writeback > 1 || (r->shareability != 2 && r->shareability != 3) ||
            r->physical >= output_limit || r->bytes > output_limit - r->physical)
            return ArmSmmu4KBadRange;
        if (r->iova >= input_limit || r->bytes > input_limit-r->iova) return ArmSmmu4KBadRange;
        if (i && r->iova <= previous_end) return ArmSmmu4KOverlap;
        previous_end = r->iova + (r->bytes-1);
        if (r->physical < pool + pool_bytes && pool < r->physical + r->bytes)
            return ArmSmmu4KOverlap;
        for (size_t j = 0; j < i; ++j) {
            if ((r->writeback != ranges[j].writeback || r->shareability != ranges[j].shareability || ((r->permissions ^ ranges[j].permissions) & ArmSmmu4KPrivileged)) && r->physical < ranges[j].physical + ranges[j].bytes &&
                ranges[j].physical < r->physical + r->bytes) return ArmSmmu4KOverlap;
        }
        uint64_t pages = r->bytes / PAGE;
        if (pages > config->leaf_budget - leaves) return ArmSmmu4KBudget;
        leaves += (size_t)pages;
    }
    /* Each range has at least one leaf, so the validated leaf budget also
     * bounds the range/alias loops. Sorted IOVAs make prefix counting exact. */
    unsigned levels = (config->input_bits - 12 + 8) / 9;
    unsigned start = 4 - levels;
    size_t required = 1;
    uint64_t last[3] = {UINT64_MAX, UINT64_MAX, UINT64_MAX};
    for (size_t i = 0; i < range_count; ++i) {
        for (uint64_t offset = 0; offset < ranges[i].bytes; offset += PAGE) {
            uint64_t va = ranges[i].iova + offset;
            for (unsigned level = start; level < 3; ++level) {
                uint64_t prefix = va >> (39 - 9 * level);
                if (prefix != last[level]) { ++required; last[level] = prefix; }
            }
        }
    }
    if (required > capacity) return ArmSmmu4KCapacity;
    for (size_t i = 0; i < required * 512; ++i) tables[i] = 0;
    size_t next = 1;
    for (size_t i = 0; i < range_count; ++i) {
        const A840KitRange *r = &ranges[i];
        uint64_t attributes = (1u << 11) | (1u << 10) | 3;
        if (!(r->permissions & ArmSmmu4KExecute)) attributes |= UINT64_C(3) << 53;
        if (!(r->permissions & ArmSmmu4KPrivileged)) attributes |= 1u << 6;
        if (!(r->permissions & ArmSmmu4KWrite)) attributes |= 1u << 7;
        attributes |= (uint64_t)r->shareability << 8;
        if (r->writeback) attributes |= 1u << 2;
        for (uint64_t offset = 0; offset < r->bytes; offset += PAGE) {
            uint64_t va = r->iova + offset;
            size_t table = 0;
            for (unsigned level = start; level < 3; ++level) {
                unsigned shift = 39-9*level;
                unsigned width = level==start ? config->input_bits-shift : 9;
                size_t slot = table * 512 + ((va >> shift) & ((1u<<width)-1));
                if (!tables[slot]) tables[slot] = (pool + PAGE * next++) | 3;
                table = (size_t)(((tables[slot] & ADDRESS) - pool) / PAGE);
            }
            tables[table * 512 + ((va >> 12) & 511)] = (r->physical + offset) | attributes;
        }
    }
    result->root_physical = pool;
    result->mair = 0xff44;
    result->table_pages = required;
    result->leaf_pages = leaves;
    result->start_level = start;
    return ArmSmmu4KSuccess;
}

typedef struct {
    const A840KitTableMemory *memory;
    const ArmSmmu4KConfig *c;
    const ArmSmmu4KResult *built;
    const A840KitAuditRegion *a;
    A840KitTableAuditResult *r;
    size_t range;
    uint64_t offset;
} Walk;
static int intersects(uint64_t a,uint64_t an,uint64_t b,uint64_t bn)
{return a<b+bn && b<a+an;}
static int incompatible(const A840KitRange *a,const A840KitRange *b)
{return a->writeback!=b->writeback || a->shareability!=b->shareability || ((a->permissions^b->permissions)&ArmSmmu4KPrivileged);}
static ArmSmmu4KStatus validate(const ArmSmmu4KConfig *c,const ArmSmmu4KResult *b,
    const A840KitAuditRegion *a,uint64_t root)
{
    if(!c || !b || !a || !a->ranges || !a->range_count || !a->visited ||
        !a->capacity_pages || a->capacity_pages>SIZE_MAX/4096 ||
        a->visited_bytes<a->capacity_pages || !a->read_budget ||
        c->input_bits<32 || c->input_bits>48 ||
        !(c->output_bits==32 || c->output_bits==36 || c->output_bits==40 ||
          c->output_bits==42 || c->output_bits==44 || c->output_bits==48) ||
        !c->leaf_budget || c->leaf_budget>(SIZE_MAX-1)/3 ||
        a->range_count>SIZE_MAX/sizeof(*a->ranges))return ArmSmmu4KArgument;
    if(a->range_count>c->leaf_budget)return ArmSmmu4KBudget;
    uint64_t limit=UINT64_C(1)<<c->output_bits,span=UINT64_C(1)<<c->input_bits;
    uint64_t pool_bytes=(uint64_t)a->capacity_pages*PAGE;
    if((c->table_physical&4095) || c->table_physical>=limit || pool_bytes>limit-c->table_physical)
        return ArmSmmu4KBadRange;
    if(root!=c->table_physical || b->root_physical!=root || b->mair!=0xff44 ||
        !b->table_pages || b->table_pages>a->capacity_pages || !b->leaf_pages ||
        b->start_level!=4-(c->input_bits-12+8)/9 || b->upper_region)
        return ArmSmmu4KStateMismatch;
    if(b->table_pages>a->read_budget/512)return ArmSmmu4KBudget;
    size_t leaves=0;uint64_t end=0;
    for(size_t i=0;i<a->range_count;++i) {
        const A840KitRange *r=&a->ranges[i];
        if(!r->bytes || ((r->iova|r->physical|r->bytes)&4095) ||
            !(r->permissions&ArmSmmu4KRead) || (r->permissions&~15u) ||
            r->writeback>1 || (r->shareability!=2 && r->shareability!=3) ||
            r->physical>=limit || r->bytes>limit-r->physical ||
            r->iova>=span || r->bytes>span-r->iova)return ArmSmmu4KBadRange;
        if(i && r->iova<=end)return ArmSmmu4KOverlap;
        end=r->iova+r->bytes-1;
        if(intersects(r->physical,r->bytes,c->table_physical,pool_bytes))return ArmSmmu4KOverlap;
        for(size_t j=0;j<i;++j)if(incompatible(r,&a->ranges[j]) &&
            intersects(r->physical,r->bytes,a->ranges[j].physical,a->ranges[j].bytes))return ArmSmmu4KOverlap;
        uint64_t pages=r->bytes/PAGE;
        if(pages>c->leaf_budget-leaves)return ArmSmmu4KBudget;
        leaves+=(size_t)pages;
    }
    return leaves==b->leaf_pages?ArmSmmu4KSuccess:ArmSmmu4KStateMismatch;
}
static ArmSmmu4KStatus walk(Walk *w,uint64_t table,unsigned level,uint64_t base)
{
    if((table&4095) || table<w->c->table_physical ||
        (table-w->c->table_physical)/PAGE>=w->a->capacity_pages)return ArmSmmu4KBadRange;
    size_t page=(size_t)((table-w->c->table_physical)/PAGE);
    if(w->a->visited[page])return ArmSmmu4KOverlap;
    if(w->r->table_pages>=w->built->table_pages)return ArmSmmu4KStateMismatch;
    w->a->visited[page]=1;++w->r->table_pages;
    size_t initial_leaves=w->r->leaf_pages;
    unsigned shift=39-9*level;
    unsigned width=level==w->built->start_level?w->c->input_bits-shift:9;
    for(unsigned i=0;i<512;++i) {
        w->r->descriptor_physical=table+8*i;w->r->descriptor=0;
        w->r->level=level;w->r->iova=base|((uint64_t)i<<shift);w->r->expected_descriptor=0;
        if(w->r->descriptor_reads==w->a->read_budget)return ArmSmmu4KBudget;
        ++w->r->descriptor_reads;
        const uint64_t d=w->memory->mapping[(table-w->memory->physical)/8+i];
        w->r->descriptor=d;
        if(!d)continue;
        if(i>=(1u<<width) || (d&3)!=3)return ArmSmmu4KStateMismatch;
        if(level<3) {
            if(d!=((d&ADDRESS)|3))return ArmSmmu4KStateMismatch;
            ArmSmmu4KStatus status=walk(w,d&ADDRESS,level+1,base|((uint64_t)i<<shift));
            if(status)return status;
        } else {
            if(w->range==w->a->range_count)return ArmSmmu4KStateMismatch;
            const A840KitRange *r=&w->a->ranges[w->range];
            uint64_t expected=(r->physical+w->offset)|3|(1u<<11)|(1u<<10)|((uint64_t)r->shareability<<8);
            if(!(r->permissions&ArmSmmu4KExecute))expected|=UINT64_C(3)<<53;
            if(!(r->permissions&ArmSmmu4KPrivileged))expected|=1u<<6;
            if(!(r->permissions&ArmSmmu4KWrite))expected|=1u<<7;
            if(r->writeback)expected|=1u<<2;
            w->r->expected_descriptor=expected;
            if(w->r->iova!=r->iova+w->offset || d!=expected)return ArmSmmu4KStateMismatch;
            ++w->r->leaf_pages;w->offset+=PAGE;
            if(w->offset==r->bytes){++w->range;w->offset=0;}
        }
    }
    /* Empty intermediate tables are not part of the declared resource graph. */
    return w->r->leaf_pages>initial_leaves?ArmSmmu4KSuccess:ArmSmmu4KStateMismatch;
}
static ArmSmmu4KStatus mapped(const A840KitTableMemory *p,const ArmSmmu4KConfig *c,const A840KitAuditRegion *a)
{
    const uintptr_t cpu=p?(uintptr_t)p->mapping:0;
    if(!cpu || (cpu&4095) || !p->pages || p->pages>SIZE_MAX/4096 || p->pages*4096>UINTPTR_MAX-cpu ||
        p->physical!=c->table_physical || p->pages<a->capacity_pages)return ArmSmmu4KBadRange;
    return ArmSmmu4KSuccess;
}
ArmSmmu4KStatus A840KitAuditTables(const A840KitTableMemory *memory,
    const ArmSmmu4KConfig *c,const ArmSmmu4KResult *b,const A840KitAuditRegion *a,
    uint64_t root,A840KitTableAuditResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(A840KitTableAuditResult){0};
    ArmSmmu4KStatus status=validate(c,b,a,root);
    if(!status)status=mapped(memory,c,a);
    if(status)return status;
    for(size_t i=0;i<a->capacity_pages;++i)a->visited[i]=0;
    Walk w={memory,c,b,a,r,0,0};
    status=walk(&w,root,b->start_level,0);if(status)return status;
    if(r->table_pages!=b->table_pages || r->leaf_pages!=b->leaf_pages || w.range!=a->range_count)
        return ArmSmmu4KStateMismatch;
    r->complete=1;return ArmSmmu4KSuccess;
}
