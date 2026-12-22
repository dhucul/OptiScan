// Test adapter. No physical drive access or write command is linked.
#define NOMINMAX
#include "OpticalDrive.h"
#include "InterruptHandler.h"
#include "CueSheetImport.h"
#include "AudioFileSource.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>
#include <string>
#include <cstring>
namespace fs = std::filesystem;
static std::string mode;
static unsigned calls, requested;
static DWORD scanEnd=1013, specialAt=MAXDWORD;
static int specialAdr=0;
static DWORD be(const BYTE* p) {
    return (DWORD(p[0])<<24)|(DWORD(p[1])<<16)|(DWORD(p[2])<<8)|p[3];
}
void ScsiDrive::Close() {}
void ScsiDrive::SetSpeed(int,int) {}
bool ScsiDrive::CheckC2Support() {return false;}
bool ScsiDrive::SendSCSI(void* c,BYTE l,void* b,DWORD n,bool in,DWORD sec) {
    return SendSCSIWithSense(c,l,b,n,nullptr,nullptr,nullptr,in,sec,nullptr);
}
bool ScsiDrive::SendSCSIWithSense(void* c,BYTE,void* b,DWORD n,BYTE*,BYTE*,BYTE*,bool,DWORD,DWORD* got) {
    auto cmd=static_cast<BYTE*>(c), data=static_cast<BYTE*>(b);
    if(got) *got=0;
    if(++calls>25000) throw std::runtime_error("command budget exceeded");
    if(cmd[0]==0x43 || cmd[0]==0x51 || cmd[0]==0x52) {
        if(cmd[0]==0x52) requested=be(cmd+2);
        std::string path=cmd[0]==0x43 ? "toc"+std::to_string(cmd[2]) : cmd[0]==0x51 ? "disc" : "track";
        std::ifstream f(path,std::ios::binary);
        if(!f) return false;
        f.read(reinterpret_cast<char*>(data),n);
        if(got) *got=static_cast<DWORD>(f.gcount());
        if(mode=="cancel" && cmd[0]==0x52) g_interrupt.SetInterrupted(true);
        return true;
    }
    if(cmd[0]==0xbe && mode=="scan") {
        auto at=be(cmd+2);
        if(at>=scanEnd || cmd[10]==1 || (at==specialAt && !specialAdr)) return false;
        memset(data,0,n);
        if(cmd[10]==2 && n>=16) {
            auto q=data+n-16;
            q[0]=1; q[1]=at<450 ? 1:2;
            q[2]=(at<75 || (at>=450 && at<600)) ? 0:1;
            if(at==specialAt) {
                q[0]=BYTE(specialAdr);
                q[9]=BinToBcd(BYTE(at%75));
            }
        }
        if(got) *got=n;
        return true;
    }
    return false;
}
int wmain(int argc,wchar_t** argv) {
    if(argc<2) return 2;
    mode=fs::path(argv[1]).string();
    if(mode=="scan" && argc==5) {
        scanEnd=std::stoul(argv[2]);
        specialAt=std::stoul(argv[3]);
        specialAdr=std::stoi(argv[4]);
    }
    OpticalDrive drive;
    DiscInfo d;
    std::string e;
    bool ok=false;
    std::ostringstream out;
    if(mode=="toc" || mode=="reuse" || mode=="scan" || mode=="cancel" || mode=="firmware") {
        if(mode=="reuse") {d.sessionCount=3; d.tocRepaired=true; d.tocLBAsRecovered=true; d.tracks.resize(5);}
        ok=mode=="toc" || mode=="reuse" ? drive.ReadFullTOC(d) : drive.ScanDiscWithoutTOC(d);
        out<<d.leadOutLBA<<" "<<d.sessionCount<<" "<<d.tocRepaired<<" "<<d.tocLBAsRecovered;
        for(auto& t:d.tracks) out<<" "<<t.trackNumber<<","<<t.startLBA<<","<<t.endLBA<<","<<t.pregapLBA<<","<<t.session;
        if(mode=="cancel") out<<" "<<calls;
    } else if(mode=="track") {
        DWORD at=0,count=0; bool audio=false; int session=0,type=0;
        ok=drive.GetDriveRef().ReadTrackInfo(2,at,count,audio,session,type);
        out<<requested<<" "<<at<<" "<<count<<" "<<session;
    } else if(mode=="image") {
        std::vector<OpticalDrive::TrackWriteInfo> tracks;
        std::string title,performer,catalog;
        DWORD sectors=0;
        ok=drive.LoadWriteSource(L"album.bin",L"album.cue",L"",tracks,sectors,title,performer,catalog,false);
        out<<sectors;
        for(auto& t:tracks) out<<" "<<t.trackNumber<<","<<t.startLBA<<","<<t.endLBA;
    } else if(mode=="import" || mode=="empty") {
        CueImportSheet s;
        std::vector<uint32_t> counts;
        for(int i=2;i<argc;++i) counts.push_back(std::stoul(argv[i]));
        std::vector<BinSegment> seg;
        std::vector<TrackPlacement> p;
        uint64_t total=0;
        ok=(mode=="empty" || ParseCueSheetForImport(fs::absolute("album.cue").wstring(),s,e))
           && BuildBinLayout(s,counts,seg,p,total,e);
        out<<total;
        for(auto& t:p) out<<" "<<t.trackNumber<<","<<t.binIndex01<<","<<t.binIndex00;
        if(!ok) out<<" "<<e;
    } else if(mode=="decoder") {
        const int scenario=std::stoi(argv[2]);
        int waits=0,stops=0;
        const auto result=WaitForDecoder([&](DWORD ms)->DWORD {
            ++waits;
            if(waits>2 || ms!=(stops?2000:100)) throw std::runtime_error("unbounded decoder wait");
            if(waits==1) return scenario==3 ? WAIT_FAILED : WAIT_TIMEOUT;
            return scenario>=2 ? WAIT_TIMEOUT : WAIT_OBJECT_0;
        },[&]{++stops;},[&]{return scenario==1 || scenario==2;});
        ok=true;
        out<<int(result)<<" "<<waits<<" "<<stops;
    } else if(mode=="wav") {
        WavPayload p;
        ok=ProbeWavFile(L"album.wav",p,e);
        out<<p.dataBytes<<" "<<e;
    } else if(mode=="offset") {
        ok=ApplyFileSampleOffset(L"album.bin",std::stoi(argv[2]),fs::file_size("album.bin"));
    } else return 2;
    std::cout<<"\nRESULT "<<(ok?"OK ":"ERR ")<<out.str()<<"\n";
}
bool ScsiDrive::GetModePage2A(std::vector<BYTE>&){return false;}
bool OpticalDrive::DetectHiddenTrack(DiscInfo&){return false;}
std::wstring GetWorkingDirectory(){return fs::current_path().wstring();}
bool ScsiDrive::SendSCSIWithDetails(void*,BYTE,void*,DWORD,ScsiCommandSense&,bool,DWORD,DWORD*){return false;}
namespace GuiInput {int PromptInt(const char*,const char*,int,int,int,bool*){return 0;}}
bool ScsiDrive::Open(wchar_t){return false;}
bool ScsiDrive::LookupAccurateRipOffset(DriveOffsetInfo&){return false;}
