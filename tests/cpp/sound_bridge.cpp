#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
typedef uint32_t U32;
typedef int32_t S32;
typedef uint16_t U16;
typedef unsigned char U8;
typedef float F32;
const int XSND_VOICE_COUNT=64;
enum sound_category {SND_CAT_GAME, SND_CAT_DIALOG, SND_CAT_MUSIC, SND_CAT_CUTSCENE, SND_CAT_UI, SND_CAT_NUM_CATEGORIES};
enum isound_effect {iSND_EFFECT_NONE};
typedef void (*iSndExternalCallback)(U32);
struct Vec {float x,y,z;};
struct xSndVoiceInfo {
    U32 assetID,sndID,parentID,flags,lock_owner,sample_rate,priority;
    float vol,pitch,innerRadius2,outerRadius2;
    Vec playPos; sound_category category;
};
struct { xSndVoiceInfo voice[64]; Vec pos,right; float categoryVolFader[5]; U32 stereo; } gSnd;
struct iSndFileInfo {U32 ID,assetID; U16 sample_rate;};
struct AssetType {U32 typetag;};
struct st_PKR_ASSET_TOCINFO {U32 aid; AssetType* typeref; U32 sector,plus_offset,size; void* mempos;};
static U32 table[14]={1,0,0x70474156,0x20,123,160,22050,0,0,0,0,0,0,0};
static uint64_t now=100;
static bool actual=true, active[64], paused[64];
static U32 opened_offset;
static const char* opened_path;
static unsigned opened_priority;
static bool opened_protected;
static float params_left, params_right, params_ratio;
void* xSTFindAssetByType(U32,int bank,U32* size) { *size=sizeof(table); return bank==0 ? table : 0; }
bool xSTGetAssetInfo(U32,st_PKR_ASSET_TOCINFO* p)
{ static AssetType type={0x534e4453}; p->sector=123; p->plus_offset=7; p->size=actual?160:0; p->typeref=&type; return true; }
const char* xST_xAssetID_HIPFullPath(U32) { return "HB/HB02.HOP"; }
void* xJaw_FindData(U32) { static S32 frames=120; return &frames; }
void xSndInternalUpdateVoicePos(xSndVoiceInfo*) {}
uint64_t platform_time_us() { return now; }
extern "C" void psp_cutscene_clock_reset(void) {}
void platform_log(const char*,...) {}
bool psp_audio_init() { return true; }
void psp_audio_exit() {}
void psp_audio_clear() { memset(active,0,sizeof(active)); }
bool psp_audio_play(int v,const char* p,unsigned offset,unsigned,unsigned,bool,bool pause,unsigned priority,bool protect)
{ active[v]=true; paused[v]=pause; opened_offset=offset; opened_path=p;
  opened_priority=priority; opened_protected=protect; return true; }
void psp_audio_stop(int v) {active[v]=false;}
void psp_audio_pause(int v,bool p) {paused[v]=p;}
void psp_audio_params(int,float left,float right,float ratio)
{ params_left=left; params_right=right; params_ratio=ratio; }
bool psp_audio_active(int v) {return active[v];}
void psp_audio_suspend(bool) {}
S32 pkr_sector_size=32;
#include "../../src/port/Core/psp/iSnd.cpp"
static void check_stereo_screen_axes()
{
    iSndInit();
    gSnd.stereo=1;gSnd.categoryVolFader[SND_CAT_GAME]=1;
    xSndVoiceInfo& v=gSnd.voice[0];
    v.flags=9;v.vol=1;v.sample_rate=22050;v.category=SND_CAT_GAME;
    v.innerRadius2=100;v.outerRadius2=10000;
    // Independent screen basis: exactly cross(forward,up), as in gumLookAt.
    // Test yaw, pitch and both sides; no global swapping of PCM output channels.
    for(unsigned yaw=0;yaw<8;yaw++)for(int pitch=-1;pitch<=1;pitch++)
    {
        float a=yaw*0.7853981634f,p=pitch*0.5f;
        Vec at={sinf(a)*cosf(p),sinf(p),cosf(a)*cosf(p)};
        Vec up={-sinf(a)*sinf(p),cosf(p),-cosf(a)*sinf(p)};
        Vec side={at.y*up.z-at.z*up.y,at.z*up.x-at.x*up.z,at.x*up.y-at.y*up.x};
        gSnd.right.x=cosf(a);gSnd.right.y=0;gSnd.right.z=-sinf(a);
        for(int sign=-1;sign<=1;sign+=2)
        {
            v.playPos.x=side.x*5*sign;v.playPos.y=side.y*5*sign;v.playPos.z=side.z*5*sign;
            s_params_valid[0]=false;sound_params(0);
            if(sign>0)assert(params_right>0.999f && params_left<0.001f);
            else assert(params_left>0.999f && params_right<0.001f);
            assert(params_ratio==0.5f);
            // Mono must remain centered even for a source at either screen edge.
            gSnd.stereo=0;sound_params(0);assert(params_left==params_right);
            gSnd.stereo=1;
        }
        v.playPos.x=at.x*5;v.playPos.y=at.y*5;v.playPos.z=at.z*5;
        sound_params(0);assert(fabsf(params_left-params_right)<0.0001f);
    }
    // Position-independent music/UI sounds stay centered; attenuation/category
    // volume and zero-distance sources still apply in the original order.
    v.flags=1;v.vol=0.7f;gSnd.categoryVolFader[0]=0.5f;sound_params(0);
    assert(fabsf(params_left-0.35f)<0.0001f && params_left==params_right);
    v.flags=9;v.playPos.x=v.playPos.y=v.playPos.z=0;sound_params(0);
    assert(fabsf(params_left-0.35f)<0.0001f && params_left==params_right);
    v.playPos.x=200;sound_params(0);assert(params_left==0 && params_right==0);
    memset(&gSnd,0,sizeof(gSnd));
}
static void check_stream_pool_eviction_and_locks()
{
    memset(&gSnd, 0, sizeof(gSnd));
    iSndInit();
    gSnd.stereo = 1;
    for (int c = 0; c < 5; ++c) gSnd.categoryVolFader[c] = 1.0f;

    // Fill all 6 stream slots: music (0), 2D narration (1), 4 looping 3D waterfalls (2..5)
    // with slot 4 muted (out of range) and slot 3 quieter than slots 2 and 5.
    gSnd.voice[0].flags = 0x8005U; gSnd.voice[0].sndID = 10; gSnd.voice[0].priority = 255;
    gSnd.voice[0].category = SND_CAT_MUSIC; gSnd.voice[0].vol = 1.0f;
    s_params_valid[0] = true; s_last_left[0] = 0.7f; s_last_right[0] = 0.7f;

    gSnd.voice[1].flags = 0x25U; gSnd.voice[1].sndID = 11; gSnd.voice[1].priority = 128;
    gSnd.voice[1].category = SND_CAT_GAME; gSnd.voice[1].vol = 0.65f;
    s_params_valid[1] = true; s_last_left[1] = 0.0f; s_last_right[1] = 0.0f; // fade-in narration stays protected

    for (int i = 2; i < 6; ++i)
    {
        gSnd.voice[i].flags = 0x802DU; // active + stream + 3D + effects + loop
        gSnd.voice[i].sndID = (U32)(10 + i);
        gSnd.voice[i].priority = 128;
        gSnd.voice[i].category = SND_CAT_GAME;
        gSnd.voice[i].vol = 0.9f;
        gSnd.voice[i].innerRadius2 = 25.0f;
        gSnd.voice[i].outerRadius2 = 100.0f;
        s_params_valid[i] = true;
        s_real_voice[i] = true;
        active[i] = true;
    }
    s_last_left[2] = 0.8f; s_last_right[2] = 0.8f;
    s_last_left[3] = 0.2f; s_last_right[3] = 0.2f; // quietest audible
    s_last_left[4] = 0.0f; s_last_right[4] = 0.0f; // muted out-of-range
    s_last_left[5] = 0.6f; s_last_right[5] = 0.6f;

    // 1. Player voice line (2D non-looping SNDS, prio=128) must evict muted slot 4 first.
    S32 slot = iSndFindFreeVoice(128, 4U | 0x20U, 0);
    assert(slot == 4);
    assert(!(gSnd.voice[4].flags & 1U) && !active[4]);

    // Occupy slot 4 with another audible looping waterfall.
    gSnd.voice[4].flags = 0x802DU; gSnd.voice[4].sndID = 20; gSnd.voice[4].priority = 128;
    gSnd.voice[4].category = SND_CAT_GAME; s_params_valid[4] = true;
    s_last_left[4] = 0.5f; s_last_right[4] = 0.5f; active[4] = true;

    // 2. Another looping ambient stream (prio=128) cannot evict audible prio=128 streams.
    assert(iSndFindFreeVoice(128, 0x8004U, 0) == -1);

    // 3. Player voice line (2D non-looping SNDS, prio=128 -> effective 220) evicts quietest audible slot 3.
    slot = iSndFindFreeVoice(128, 4U | 0x20U, 0);
    assert(slot == 3);
    assert(!(gSnd.voice[3].flags & 1U) && !active[3]);

    // 4. Protected streams (music, dialog, cutscene, 2D narration, locked owner) are never evicted.
    gSnd.voice[2].category = SND_CAT_DIALOG;
    gSnd.voice[3].flags = 5U; gSnd.voice[3].category = SND_CAT_CUTSCENE; gSnd.voice[3].priority = 255;
    gSnd.voice[4].lock_owner = 0x1234U;
    gSnd.voice[5].flags = 0x25U; gSnd.voice[5].category = SND_CAT_GAME; gSnd.voice[5].priority = 128; // 2D narration
    assert(iSndFindFreeVoice(128, 4U | 0x20U, 0) == -1);

    // 5. Locked stream owner always reuses its own slot, even when other slots are free.
    gSnd.voice[3].flags &= ~1U;
    assert(iSndFindFreeVoice(128, 4U | 0x20U, 0x1234U) == 4);
    assert(!(gSnd.voice[4].flags & 1U));

    // 6. iSndSceneExit() clears lock_owner so interrupted talkboxes cannot leak stream slots.
    gSnd.voice[4].lock_owner = 0x1234U;
    gSnd.voice[5].lock_owner = 0x5678U;
    iSndSceneExit();
    for (U32 i = 0; i < 6; ++i) assert(gSnd.voice[i].lock_owner == 0);
    assert(iSndFindFreeVoice(128, 4U | 0x20U, 0) == 0);

    memset(&gSnd, 0, sizeof(gSnd));
}

int main()
{
    check_stereo_screen_axes();
    check_stream_pool_eviction_and_locks();
    iSndInit();
    iSndFileInfo* info=iSndLookup(123);
    assert(((U32*)info)[2]==22050 && ((U32*)info)[25]==1);
    xSndVoiceInfo& v=gSnd.voice[0];
    v.assetID=123;v.sndID=456;v.flags=5;v.vol=1;v.sample_rate=22050;v.category=SND_CAT_DIALOG;v.priority=121;
    assert(iSndPlay(&v) == 456);
    assert(fabsf(iSndGetVol(456) - 1.0f) < 0.0001f);
    assert(opened_offset==123*32+7 && !strcmp(opened_path,"HB/HB02.HOP"));
    assert(s_real_voice[0] && active[0]);
    assert(opened_priority==121 && opened_protected);
    v.category=SND_CAT_GAME; assert(iSndPlay(&v) == 456); assert(opened_protected);
    assert(opened_priority >= 220);
    // Out-of-range 3D game SFX start at priority 0 so they cannot evict audible voices.
    v.flags=9; v.priority=128; v.innerRadius2=100; v.outerRadius2=10000;
    gSnd.pos.x=gSnd.pos.y=gSnd.pos.z=0; v.playPos.x=200; v.playPos.y=0; v.playPos.z=0;
    assert(iSndPlay(&v) == 456); assert(!opened_protected && opened_priority==0);
    v.flags=5; v.priority=121;
    v.category=SND_CAT_MUSIC; assert(iSndPlay(&v) == 456); assert(opened_protected);
    v.category=SND_CAT_CUTSCENE; assert(iSndPlay(&v) == 456); assert(opened_protected);
    v.category=SND_CAT_DIALOG;
    v.parentID=789; assert(iSndIsPlaying(0,789)); assert(!iSndIsPlaying(0,790));
    iSndPause(456,1);assert(paused[0]);
    iSndSuspendCD(1);iSndPause(456,0);assert(paused[0]);
    iSndSuspendCD(0);assert(!paused[0]);
    // Cutscene priming/bad-read sentinel must stop decoder time, independent of
    // user/CD pause. Releasing either pause must not release another owner.
    v.category=SND_CAT_CUTSCENE; v.pitch=-99999.0f;
    assert(iSndPlay(&v) == 456);assert(paused[0]);
    iSndUpdate();assert(paused[0] && params_ratio==0.5f);
    iSndPause(456,1);iSndSetPitch(456,0);assert(paused[0]);
    iSndPause(456,0);assert(!paused[0]);
    iSndSetPitch(456,-99999);iSndSuspendCD(1);iSndSuspendCD(0);assert(paused[0]);
    iSndStartStereo(456,0,0);assert(!paused[0]);
    iSndSetPitch(456,12);assert(params_ratio==1.0f);
    iSndSetPitch(456,0);v.category=SND_CAT_DIALOG;
    active[0]=false;iSndUpdate();assert(!(v.flags&1));
    assert(iSndGetVol(456) == 0.0f);
    // Explicit iSndStop clears sndID and flags (preserving lock_owner) so stale
    // handles cannot query or mutate the stopped slot.
    v.flags=5; v.sndID=456; v.vol=0.8f; v.lock_owner=0xBEEF;
    assert(iSndPlay(&v) == 456);
    assert(fabsf(iSndGetVol(456) - 0.8f) < 0.0001f);
    iSndStop(456);
    assert(v.sndID == 0 && v.flags == 0 && v.lock_owner == 0xBEEF && !active[0]);
    assert(iSndGetVol(456) == 0.0f && iSndGetVol(0) == 0.0f);
    iSndSetVol(456, 0.25f);
    assert(fabsf(v.vol - 0.8f) < 0.0001f);
    v.lock_owner = 0; v.sndID = 456;
    actual=false;v.flags=5;now=1000;
    assert(iSndPlay(&v) == 456);assert(!s_real_voice[0]);
    iSndPause(456,1);now=4000000;iSndUpdate();assert(v.flags&1);
    iSndPause(456,0);now+=3000000;iSndUpdate();assert(!(v.flags&1));
    v.flags=5;assert(iSndPlay(&v) == 456);iSndSceneExit();assert(v.flags==0 && v.sndID==0);
    assert(!active[0] && s_voice_expire_us[0]==0 && s_voice_pause_us[0]==0);
    iSndExit();
}
