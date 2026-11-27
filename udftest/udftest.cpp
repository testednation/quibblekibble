/* Load the real udf.efi driver, then enumerate SimpleFileSystem volumes.
 * All output goes to ConOut (visible in standalone app context). */

#include <efi.h>
#include <efilink.h>
#include <stddef.h>
#include <string.h>

extern "C" void* memcpy(void* d, const void* s, size_t n){unsigned char*a=(unsigned char*)d;const unsigned char*b=(const unsigned char*)s;while(n--)*a++=*b++;return d;}
extern "C" void* memset(void* d,int c,size_t n){unsigned char*p=(unsigned char*)d;while(n--)*p++=(unsigned char)c;return d;}
extern "C" int memcmp(const void*a,const void*b,size_t n){const unsigned char*x=(const unsigned char*)a,*y=(const unsigned char*)b;while(n--){if(*x!=*y)return(int)*x-(int)*y;x++;y++;}return 0;}

static EFI_SYSTEM_TABLE* st; static EFI_BOOT_SERVICES* bs;
static void outa(const char* s){UINTN n=0;while(s[n])n++;CHAR16 w[600];UINTN i;for(i=0;i<n&&i<599;i++)w[i]=(CHAR16)s[i];w[i]=0;st->ConOut->OutputString(st->ConOut,w);}
static void outn(unsigned long long v){char b[24];int i=0;if(!v)b[i++]='0';while(v){b[i++]='0'+(v%10);v/=10;}char r[24];for(int j=0;j<i;j++)r[j]=b[i-1-j];r[i]=0;outa(r);}
static void outhex(unsigned long long v){const char*h="0123456789abcdef";char b[20];int i=0;if(!v)b[i++]='0';while(v){b[i++]=h[v&15];v>>=4;}char r[20];for(int j=0;j<i;j++)r[j]=b[i-1-j];r[i]=0;outa(r);}

static EFI_DEVICE_PATH_PROTOCOL* make_path(EFI_DEVICE_PATH_PROTOCOL* fs, const CHAR16* path){
    UINTN fslen=0; const EFI_DEVICE_PATH_PROTOCOL* p=fs;
    while(p->Type!=END_DEVICE_PATH_TYPE){UINTN n=DevicePathNodeLength(p);fslen+=n;p=(EFI_DEVICE_PATH_PROTOCOL*)((unsigned char*)p+n);}
    UINTN plen=0;while(path[plen])plen++;
    UINTN fplen=offsetof(FILEPATH_DEVICE_PATH,PathName[0])+plen*2+2;
    void* op=NULL; bs->AllocatePool(EfiLoaderData,fslen+fplen+sizeof(EFI_DEVICE_PATH_PROTOCOL),&op);
    EFI_DEVICE_PATH_PROTOCOL* dp=(EFI_DEVICE_PATH_PROTOCOL*)op;
    memcpy(dp,fs,fslen);
    FILEPATH_DEVICE_PATH* fp=(FILEPATH_DEVICE_PATH*)((unsigned char*)dp+fslen);
    fp->Header.Type=MEDIA_DEVICE_PATH; fp->Header.SubType=MEDIA_FILEPATH_DP;
    SetDevicePathNodeLength(&fp->Header,fplen);
    memcpy(fp->PathName,path,(plen+1)*2);
    EFI_DEVICE_PATH_PROTOCOL* end=(EFI_DEVICE_PATH_PROTOCOL*)((unsigned char*)dp+fslen+fplen);
    SetDevicePathEndNode(end);
    return dp;
}

extern "C" EFI_STATUS EFIAPI efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable){
    st=SystemTable; bs=SystemTable->BootServices;
    st->ConOut->ClearScreen(st->ConOut);
    outa("DRVTEST: start\n");
    EFI_GUID li_g=EFI_LOADED_IMAGE_PROTOCOL_GUID;
    EFI_LOADED_IMAGE_PROTOCOL* img;
    EFI_STATUS s=bs->OpenProtocol(ImageHandle,&li_g,(void**)&img,ImageHandle,NULL,EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
    if(EFI_ERROR(s)){outa("DRVTEST: no image\n");return s;}
    outa("DRVTEST: got image\n");
    EFI_GUID dp_g=EFI_DEVICE_PATH_PROTOCOL_GUID;
    EFI_DEVICE_PATH_PROTOCOL* devpath;
    s=bs->OpenProtocol(img->DeviceHandle,&dp_g,(void**)&devpath,ImageHandle,NULL,EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
    if(EFI_ERROR(s)){outa("DRVTEST: no devpath 0x");outhex(s);outa("\n");return s;}
    outa("DRVTEST: got devpath\n");
    static const CHAR16 rel[]={'\\','E','F','I','\\','B','O','O','T','\\','d','r','i','v','e','r','s','\\','u','d','f','.','e','f','i',0};
    EFI_DEVICE_PATH_PROTOCOL* dp=make_path(devpath,rel);
    EFI_HANDLE dh=NULL;
    s=bs->LoadImage(FALSE,ImageHandle,dp,NULL,0,&dh);
    if(EFI_ERROR(s)){outa("DRVTEST: LoadImage 0x");outhex(s);outa("\n");return s;}
    outa("DRVTEST: loaded\n");
    s=bs->StartImage(dh,NULL,NULL);
    outa("DRVTEST: StartImage 0x");outhex(s);outa("\n");

    EFI_GUID fs_g=EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
    EFI_GUID blk_g=EFI_BLOCK_IO_PROTOCOL_GUID;

    /* For each BlockIo handle, report block size and whether FS is installed. */
    EFI_HANDLE* bh=NULL;UINTN bn=0;
    bs->LocateHandleBuffer(ByProtocol,&blk_g,NULL,&bn,&bh);
    outa("DRVTEST: BlockIo handles=");outn(bn);outa("\n");
    EFI_HANDLE cdhandle=NULL;
    for(UINTN i=0;i<bn;i++){
        EFI_BLOCK_IO_PROTOCOL* b;
        if(EFI_ERROR(bs->OpenProtocol(bh[i],&blk_g,(void**)&b,ImageHandle,NULL,EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL)))continue;
        void* tmp=NULL;
        EFI_STATUS fsst=bs->OpenProtocol(bh[i],&fs_g,&tmp,ImageHandle,NULL,EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
        outa("DRVTEST: BLK ");outn(i);outa(" bs=");outn(b->Media?b->Media->BlockSize:0);
        outa(" hasFS=");outn(!EFI_ERROR(fsst));outa("\n");
        if(b->Media && b->Media->BlockSize==2048 && !EFI_ERROR(fsst) && !cdhandle) cdhandle=bh[i];
    }

    /* Reproduce Quibble's LocateDevicePath on the CD handle's device path. */
    if(cdhandle){
        EFI_GUID dp_g2=EFI_DEVICE_PATH_PROTOCOL_GUID;
        EFI_DEVICE_PATH_PROTOCOL* cdp=NULL;
        bs->OpenProtocol(cdhandle,&dp_g2,(void**)&cdp,ImageHandle,NULL,EFI_OPEN_PROTOCOL_BY_HANDLE_PROTOCOL);
        EFI_DEVICE_PATH_PROTOCOL* walk=cdp;
        EFI_HANDLE found=NULL;
        EFI_STATUS ldp=bs->LocateDevicePath(&fs_g,&walk,&found);
        outa("DRVTEST: LocateDevicePath 0x");outhex(ldp);outa(" found=");outn(found==cdhandle);outa("\n");
    } else {
        outa("DRVTEST: no CD handle with FS\n");
    }
    outa("DRVTEST: DONE\n");
    UINTN idx=0; bs->WaitForEvent(1,&st->ConIn->WaitForKey,&idx);
    return EFI_SUCCESS;
}
