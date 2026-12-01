/* zm2-slot: show or change the A/B boot slot metadata in the misc partition
 * (struct bootloader_control at offset 2048, NXP dual-bootloader layout).
 * usage: zm2-slot <misc-dev>                 show
 *        zm2-slot <misc-dev> active a|b      make slot active (priority 15, tries 7)
 *        zm2-slot <misc-dev> refresh b       reset tries of slot b to 7 (keeps it unconfirmed)
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#define OFF 2048
static uint32_t crc32(const uint8_t *p, size_t n){uint32_t c=0xFFFFFFFF;for(size_t i=0;i<n;i++){c^=p[i];for(int k=0;k<8;k++)c=(c>>1)^(0xEDB88320&-(c&1));}return ~c;}
static int prio(uint8_t *s){return s[0]&15;} static int tries(uint8_t *s){return (s[0]>>4)&7;} static int ok(uint8_t *s){return s[0]>>7;}
static void setp(uint8_t *s,int v){s[0]=(s[0]&~15)|(v&15);} static void sett(uint8_t *s,int v){s[0]=(s[0]&~0x70)|((v&7)<<4);}
int main(int c,char**v){
  if(c<2){fprintf(stderr,"usage: zm2-slot <misc-dev> [active a|b | refresh a|b]\n");return 2;}
  int fd=open(v[1],c>2?O_RDWR:O_RDONLY); if(fd<0){perror("open");return 1;}
  uint8_t b[32]; if(pread(fd,b,32,OFF)!=32){perror("read");return 1;}
  uint32_t magic; memcpy(&magic,b+4,4); uint32_t crc; memcpy(&crc,b+28,4);
  if(magic!=0x42414342||crc!=crc32(b,28)){fprintf(stderr,"bad metadata (magic %08x crc %08x/%08x), refusing\n",magic,crc,crc32(b,28));return 1;}
  for(int i=0;i<2;i++){uint8_t*s=b+12+2*i;printf("slot %c: priority %d tries %d successful %d\n",'a'+i,prio(s),tries(s),ok(s));}
  printf("suffix %.4s last_boot %d\n",(char*)b,b[20]);
  if(c<4) return 0;
  int t=v[3][0]-'a'; if(t<0||t>1){fprintf(stderr,"slot must be a or b\n");return 2;}
  uint8_t *ts=b+12+2*t,*os=b+12+2*(1-t);
  if(!strcmp(v[2],"active")){ setp(ts,15); sett(ts,7); if(prio(os)==15) setp(os,14); }
  else if(!strcmp(v[2],"refresh")){ if(prio(ts)==0){fprintf(stderr,"slot unbootable, not touching\n");return 1;} sett(ts,7); }
  else {fprintf(stderr,"unknown command\n");return 2;}
  crc=crc32(b,28); memcpy(b+28,&crc,4);
  if(pwrite(fd,b,32,OFF)!=32){perror("write");return 1;} fsync(fd); close(fd);
  printf("written:\n"); for(int i=0;i<2;i++){uint8_t*s=b+12+2*i;printf("slot %c: priority %d tries %d successful %d\n",'a'+i,prio(s),tries(s),ok(s));}
  return 0;
}
