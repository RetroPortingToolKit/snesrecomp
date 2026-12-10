#include "superfx_starfox_material.h"

#include <string.h>

static uint8_t image_byte(const SuperFx *f,uint8_t bank,uint16_t at) {
  return f->rom[(((uint32_t)(bank&0x3fu)<<15)|(at&0x7fffu))&f->rom_mask];
}
static uint16_t image_word(const SuperFx *f,uint8_t bank,uint16_t at) {
  return (uint16_t)(image_byte(f,bank,at)|
      ((uint16_t)image_byte(f,bank,(uint16_t)(at+1u))<<8));
}
static uint16_t word(const SuperFx *f,uint16_t at) {
  const uint32_t bank=(uint32_t)f->rambr<<16;
  return (uint16_t)(f->ram[(bank|at)&f->ram_mask]|
      ((uint16_t)f->ram[(bank|(uint16_t)(at+1u))&f->ram_mask]<<8));
}
static void store(SuperFxSemanticOutput *out,uint16_t at,uint16_t value) {
  const uint32_t bank=(uint32_t)out->core->rambr<<16;
  superfx_semantic_store8(out,bank|at,(uint8_t)value);
  superfx_semantic_store8(out,bank|(uint16_t)(at+1u),(uint8_t)(value>>8));
}
static int16_t signed_word(uint16_t value) {
  return value<0x8000u?(int16_t)value:(int16_t)((int32_t)value-65536);
}
static int16_t signed_byte(uint8_t value) {
  return value<128u?(int16_t)value:(int16_t)((int16_t)value-256);
}
static void set_colour(SuperFx *f,uint8_t source) {
  f->colr=(f->por&4u)?(uint8_t)((f->colr&0xf0u)|(source>>4)):
      (f->por&8u)?(uint8_t)((f->colr&0xf0u)|(source&15u)):source;
}

static bool material_select(SuperFxSemanticOutput *out,
    uint16_t colour_address,bool direct_colour,uint16_t colour_number,
    SuperFxStarFoxMaterialRecord *record,
    void *context,SuperFxStarFoxMaterial *material) {
  if (!out || !out->core || !material || !out->core->rom_size ||
      !out->core->ram_size) return false;
  SuperFx *f=out->core;
  memset(material,0,sizeof(*material));
  const uint16_t flags=word(f,0x0054);
  const uint8_t shape_bank=(uint8_t)(word(f,0x001c)&0x7fu);
  material->source_flags=flags;material->shape_bank=shape_bank;
  material->direct_colour=direct_colour;
  if (shape_bank>=0x40u) return false; // This source shape protocol is LoROM.
  if (!direct_colour) f->r[2].data=colour_address;
  if (!direct_colour && (flags&0x2000u) && !(flags&0x1000u)) {
    material->kind=kSuperFxMaterialShadow;
    f->por=2;set_colour(f,9);
    store(out,0x0058,0);store(out,0x0042,0);
  } else {
    uint16_t pointer=(uint16_t)(word(f,0x004a)+
        2u*(direct_colour?colour_number:image_byte(f,shape_bank,colour_address)));
    /* A repeated physical descriptor with the same fixed frame inputs is
     * an actual animated-data cycle. Keep preparation transactional rather
     * than imposing a time limit or allowing an infinite host loop. */
    uint8_t visited[4096]={0};
    uint16_t descriptor;
    for (;;) {
      const uint16_t physical=pointer&0x7fffu;
      const uint8_t bit=(uint8_t)(1u<<(physical&7u));
      if (visited[physical>>3]&bit) return false;
      visited[physical>>3]|=bit;
      descriptor=image_word(f,3,pointer);
      SuperFxStarFoxMaterialStep step={pointer,descriptor,0,0};
      if ((descriptor&0xc000u)==0x8000u) {
        const uint16_t animation=descriptor&0x3fffu;
        step.frames=image_byte(f,3,animation);
        step.selected_frame=(uint16_t)(word(f,0x0046)&(uint16_t)(step.frames-1u));
        if (record && !record(context,&step)) return false;
        pointer=(uint16_t)(animation+1u+2u*step.selected_frame);
        continue;
      }
      if (record && !record(context,&step)) return false;
      break;
    }
    material->descriptor=descriptor;
    if ((descriptor&0xc000u)==0xc000u) {
      material->kind=kSuperFxMaterialSmooth;
      store(out,0x0042,0xfffe);
      store(out,0x0058,(uint16_t)(0x0800u|((descriptor>>4)&0xf0u)));
    } else {
      store(out,0x0058,0);
      const bool textured=(descriptor&0x4000u)!=0;
      store(out,0x0042,textured?0xffffu:0u);
      if (textured) {
        material->kind=kSuperFxMaterialTexture;
        material->high_texture_nibble=(descriptor&0x80u)!=0;
        if (material->high_texture_nibble) store(out,0x0058,0x0400);
        const uint16_t table=(uint16_t)(0x8918u+3u*(descriptor&0x7fu));
        store(out,0x0096,image_word(f,3,table));
        store(out,0x0094,image_byte(f,3,(uint16_t)(table+2u)));
        const uint16_t coordinates=image_word(f,3,
            (uint16_t)(0x8a3eu+2u*((descriptor>>8)&0x3fu)));
        store(out,0x00c2,image_word(f,3,coordinates));
        store(out,0x0082,(uint16_t)(coordinates+2u));
      } else {
        const uint8_t type=(uint8_t)(descriptor>>8);
        uint8_t colour;
        if (type==63u) {
          material->kind=kSuperFxMaterialFlat;colour=(uint8_t)descriptor;
        } else if (type==62u) {
          material->kind=kSuperFxMaterialDepth;
          colour=image_byte(f,3,(uint16_t)(word(f,0x0052)+(uint8_t)descriptor));
        } else {
          material->kind=kSuperFxMaterialDiffuse;
          material->light_enabled=(flags&0x8000u)!=0;
          if (!material->light_enabled) colour=type;
          else {
            const uint16_t shades=image_word(f,3,
                (uint16_t)(word(f,0x004c)+2u*type));
            uint16_t sum=0;
            for (unsigned axis=0;axis<3;++axis)
              sum=(uint16_t)(sum+signed_byte(image_byte(f,shape_bank,
                  (uint16_t)(colour_address+1u+axis)))*
                  signed_byte((uint8_t)word(f,(uint16_t)(0x00f4u+2u*axis))));
            const int32_t value=signed_word(sum);
            int32_t intensity=value>=0?value/1024:-((-value+1023)/1024);
            if (intensity<6) {material->light_clamp=-1;intensity=6;}
            else if (intensity>=16) {material->light_clamp=1;intensity=15;}
            colour=image_byte(f,3,(uint16_t)(shades+intensity-6));
          }
        }
        set_colour(f,colour);
      }
    }
  }
  material->colr=f->colr;material->por=f->por;
  f->rombr=shape_bank;f->r[14].data=colour_address;
  f->romdr=image_byte(f,shape_bank,colour_address);f->romcl=0;
  return true;
}

bool superfx_starfox_material(SuperFxSemanticOutput *out,
    uint16_t colour_address,SuperFxStarFoxMaterialRecord *record,
    void *context,SuperFxStarFoxMaterial *material) {
  return material_select(out,colour_address,false,0,record,context,material);
}

bool superfx_starfox_material_colour(SuperFxSemanticOutput *out,
    uint16_t colour_number,SuperFxStarFoxMaterialRecord *record,
    void *context,SuperFxStarFoxMaterial *material) {
  if (!out || !out->core) return false;
  return material_select(out,out->core->r[2].data,true,colour_number,
                         record,context,material);
}
