#include "global.h"
#include "money.h"
#include "strings.h"
#include "malloc.h"
#include "bg.h"
#include "battle.h"
#include "data.h"
#include "event_data.h"
#include "gpu_regs.h"
#include "main.h"
#include "menu.h"
#include "overworld.h"
#include "battle_main.h"
#include "link.h"
#include "load_save.h"
#include "pokemon.h"
#include "recorded_battle.h"
#include "player_look.h"
#include "battle_setup.h"
#include "palette.h"
#include "script.h"
#include "sound.h"
#include "sprite.h"
#include "pokemon_icon.h"
#include "string_util.h"
#include "task.h"
#include "text.h"
#include "window.h"
#include "remote_battle.h"
#include "remote_player.h"
#include "remote_sio.h"
#include "remote_social.h"
#include "remote_spectate.h"
#include "constants/battle.h"
#include "constants/trainers.h"
#include "constants/characters.h"
#include "constants/rgb.h"
#include "constants/species.h"
#include "constants/opponents.h"
#include "constants/songs.h"

// Spectating: nobody can join a running battle, so the fighters tell the
// watcher what is on their screen: the four Pokémon (name, level, HP,
// status) and the battle text. A watcher gets all of it the moment it joins,
// including the last few lines, and then follows in real time.

#define LINE_MAX            96      // bytes of one battle text line, with the end mark
#define LINE_PARTS          (LINE_MAX / 8)
#define RECENT_LINES        3       // sent again to a new watcher
#define VIEW_LINES          3       // kept on the watcher's side

#define INFO_PERIOD_FRAMES      60
#define INFO_PERIOD_WATCHED     30
#define JOIN_PERIOD_FRAMES      30
#define JOIN_PERIOD_LOADING     15      // while the battle is still being set up
#define NEED_PERIOD_FRAMES      15      // the watcher says which setup pieces it still lacks
#define ACK_PERIOD_FRAMES       15      // and how far the replay has got (a loss is noticed in 20 frames)
#define NEED_FRESH_FRAMES       60
#define WATCHED_FRAMES          150     // somebody asked within the last 2.5 s
#define FIGHT_FRESH_FRAMES      180     // heard from a fighter within 3 s
#define LOST_FRAMES             300     // the fighter said nothing for 5 s: it is over
#define OVER_SHOW_FRAMES        90

// ---------------------------------------------------------------------------
// Wire
// ---------------------------------------------------------------------------

static bool8 SameBytes(const u8 *a, const u8 *b, u8 len)
{
    u8 i;

    for (i = 0; i < len; i++)
    {
        if (a[i] != b[i])
            return FALSE;
    }
    return TRUE;
}

static bool8 SpecSend(u8 sub, u8 a, u8 b, const u8 *data8)
{
    struct RemoteEvent event;
    u8 *bytes = (u8 *)&event;
    u8 i;

    bytes[0] = REMOTE_EVENT_SOCIAL;
    bytes[1] = sub;
    bytes[2] = a;
    bytes[3] = b;
    for (i = 0; i < 8; i++)
        bytes[4 + i] = data8[i];
    return RemotePlayer_TryPushTx(&event);
}

// Same recipe as the mail tag: both ends work it out from the name.
static u16 NameTagOf(const u8 *name)
{
    u16 tag = 0x1234;
    u8 i;

    for (i = 0; i < PLAYER_NAME_LENGTH && name[i] != EOS; i++)
        tag = (u16)(tag * 31 + name[i]);
    return tag;
}

// A watcher that does not know the fighter's name yet (their team has not
// arrived) asks for "Friend": the fighter answers that too. Watchers only keep
// what comes from the slot they chose, so a second fight does no harm.
static bool8 TagIsMine(u16 tag, bool8 low8)
{
    u16 mine = NameTagOf(gSaveBlock2Ptr->playerName);
    u16 friend = NameTagOf(gText_Friend);

    if (low8)
        return (tag & 0xFF) == (mine & 0xFF) || (tag & 0xFF) == (friend & 0xFF);
    return tag == mine || tag == friend;
}

// ---------------------------------------------------------------------------
// Fighter side
// ---------------------------------------------------------------------------

static EWRAM_DATA u8 sLastMon[4][8] = {0};
static EWRAM_DATA bool8 sLastMonValid[4] = {0};
static EWRAM_DATA u8 sRecent[RECENT_LINES][LINE_MAX] = {0};
static EWRAM_DATA u8 sRecentLen[RECENT_LINES] = {0};    // with the end mark
static EWRAM_DATA u8 sRecentSeq[RECENT_LINES] = {0};
static EWRAM_DATA u8 sRecentSent[RECENT_LINES] = {0};   // parts already sent
static EWRAM_DATA u8 sRecentCount = 0;
static EWRAM_DATA u8 sNextSeq = 0;
static EWRAM_DATA u32 sWatchedUntil[REMOTE_MAX_PLAYERS] = {0};   // per watcher (by slot)
static EWRAM_DATA u8 sTurnSlot = 0;
static EWRAM_DATA u32 sLastJoin = 0;
static EWRAM_DATA u32 sLastInfoSent = 0;
static EWRAM_DATA u16 sRecSent[REMOTE_MAX_PLAYERS][4] = {{0}};
static EWRAM_DATA u16 sRecSample[4][6] = {{0}};     // sizes 15 frames apart: only the oldest is sent
static EWRAM_DATA u32 sLastSample = 0;
static EWRAM_DATA bool8 sSetupDone[REMOTE_MAX_PLAYERS] = {0};
static EWRAM_DATA u8 sSetupCursor = 0;      // one cycle of setup chunks, heard by every watcher
static EWRAM_DATA u16 sPrevAck[REMOTE_MAX_PLAYERS][4] = {{0}};
static EWRAM_DATA u32 sNeedAt[REMOTE_MAX_PLAYERS] = {0};            // 0: no request yet
static EWRAM_DATA u8 sNeedFirst[REMOTE_MAX_PLAYERS] = {0};
static EWRAM_DATA u8 sNeedMask[REMOTE_MAX_PLAYERS][8] = {{0}};

#define SETUP_MONS      8
#define SETUP_PHRASE_BYTES  48      // the opponent's "won" and "lost" phrases, then the fighter's own
#define SETUP_CHUNKS    (1 + (SETUP_MONS * sizeof(struct Pokemon) + SETUP_PHRASE_BYTES) / 8)   // 107
#define NPC_HEADER_CHUNKS   5       // seed/flags, battle type + trainers, environment + counts, two player names
#define NPC_HEADER_BYTES    (NPC_HEADER_CHUNKS * 8)
#define NPC_MAX_MONS        12      // six a side
#define SPEECH_BYTES        100     // a trainer's defeat speech, with the end mark
#define NPC_TAIL_BYTES      (24 + 2 * SPEECH_BYTES)     // the player's own phrases, then two speeches
#define SETUP_CHUNKS_MAX    (NPC_HEADER_CHUNKS + (NPC_MAX_MONS * sizeof(struct Pokemon) + NPC_TAIL_BYTES + 7) / 8)   // 181

// A fight against the game's own trainers is told the same way as a friendly
// battle between players: only the starting teams and what each side picks
// are sent, and the watcher plays the fight again.
static EWRAM_DATA bool8 sNpcFight = FALSE;
static EWRAM_DATA u8 sNpcPlayerMons = 0;
static EWRAM_DATA u8 sNpcEnemyMons = 0;
static EWRAM_DATA u8 sNpcSpeechLen[2] = {0};
static EWRAM_DATA bool8 sNpcCoop = FALSE;      // a person fights beside the one being watched

bool8 RemoteSpectate_Active(void)
{
    return gRemoteVersus || sNpcFight;
}

static u8 CountSavedMons(bool8 enemy)
{
    u8 n = 0;
    u8 i;

    for (i = 0; i < PARTY_SIZE; i++)
    {
        if (GetMonData((struct Pokemon *)RecordedBattle_GetSavedMon(enemy, i), MON_DATA_SPECIES, NULL) != SPECIES_NONE)
            n = i + 1;
    }
    return n;
}

// Called as a battle begins. Only a lone player's fight against trainers can
// be watched for now; the link has to be up with somebody on it.
void RemoteSpectate_NpcBattleBegin(void)
{
    bool8 coop = RemoteBattle_IsCoopFight() && (gBattleTypeFlags & BATTLE_TYPE_INGAME_PARTNER);

    sNpcFight = FALSE;
    sNpcCoop = FALSE;
    if (gRemoteVersus || (gRemoteHumanBattle && !coop))
        return;
    if (!(gBattleTypeFlags & BATTLE_TYPE_TRAINER)
     || (gBattleTypeFlags & (BATTLE_TYPE_RECORDED_INVALID | BATTLE_TYPE_FRONTIER)))
        return;
    if (!coop && (gBattleTypeFlags & (BATTLE_TYPE_INGAME_PARTNER | BATTLE_TYPE_MULTI)))
        return;
    if (!RemotePlayer_AnyoneKnown())
        return;
    RemoteSpectate_ResetSender();
    sNpcPlayerMons = 0;
    sNpcEnemyMons = 0;
    sNpcCoop = coop;
    sNpcFight = TRUE;
}

// A fight with trainers keeps the link going and tells the others about it.
void RemoteSpectate_NpcTick(void)
{
    if (!sNpcFight)
        return;
    RemoteSio_Tick();
    RemotePlayer_DrainBattleRx();
    RemoteSpectate_BroadcastTick();
}

static u8 SetupTotal(void)
{
    if (!sNpcFight)
        return SETUP_CHUNKS;
    return NPC_HEADER_CHUNKS + (u8)(((sNpcPlayerMons + sNpcEnemyMons) * sizeof(struct Pokemon) + NPC_TAIL_BYTES + 7) / 8);
}

// How much of a speech fits, cut at a whole character.
static u8 SpeechLen(const u8 *text)
{
    u8 i = 0;

    if (text == NULL)
        return 0;
    while (text[i] != EOS)
    {
        u8 step = 1;

        if (text[i] == EXT_CTRL_CODE_BEGIN)
        {
            u8 skip = GetExtCtrlCodeLength(text[i + 1]);

            step = 1 + (skip != 0 ? skip : 1);
        }
        else if (text[i] == CHAR_EXTRA_SYMBOL || text[i] == 0xFD)
        {
            step = 2;
        }
        if (i + step > SPEECH_BYTES - 1)
            break;
        i += step;
    }
    return i;
}

static void BuildNpcChunk(u8 cursor, u8 *chunk)
{
    u8 j;

    for (j = 0; j < 8; j++)
        chunk[j] = 0;
    if (cursor == 0)
    {
        u32 seed = gRecordedBattleRngSeed;

        chunk[0] = seed & 0xFF;
        chunk[1] = (seed >> 8) & 0xFF;
        chunk[2] = (seed >> 16) & 0xFF;
        chunk[3] = seed >> 24;
        chunk[4] = 8 | (gSaveBlock2Ptr->playerGender == FEMALE ? 2 : 0);
        chunk[5] = PlayerLook_Pack();
        if (sNpcCoop)
        {
            const u8 *names[2];
            u8 genders[2];
            u8 looks[2];

            RemoteBattle_GetCoopSides(names, genders, looks);
            chunk[4] = 8 | 16 | (genders[0] == FEMALE ? 2 : 0) | (genders[1] == FEMALE ? 4 : 0);
            chunk[5] = looks[0];
            chunk[6] = looks[1];
        }
        chunk[7] = SetupTotal();
    }
    else if (cursor == 1)
    {
        u32 flags = gBattleTypeFlags & ~(BATTLE_TYPE_LINK_IN_BATTLE);

        chunk[0] = flags & 0xFF;
        chunk[1] = (flags >> 8) & 0xFF;
        chunk[2] = (flags >> 16) & 0xFF;
        chunk[3] = flags >> 24;
        chunk[4] = gTrainerBattleOpponent_A & 0xFF;
        chunk[5] = gTrainerBattleOpponent_A >> 8;
        chunk[6] = gTrainerBattleOpponent_B & 0xFF;
        chunk[7] = gTrainerBattleOpponent_B >> 8;
    }
    else if (cursor == 2)
    {
        chunk[0] = gBattleEnvironment;
        chunk[1] = sNpcPlayerMons;
        chunk[2] = sNpcEnemyMons;
        chunk[3] = gRemoteSplitTrainer ? 1 : 0;     // one trainer in both opponent places
    }
    else if (cursor < NPC_HEADER_CHUNKS)
    {
        // the names of the two players on our side, one chunk each
        if (sNpcCoop)
        {
            const u8 *names[2];
            u8 genders[2];
            u8 looks[2];

            RemoteBattle_GetCoopSides(names, genders, looks);
            for (j = 0; j < 7 && names[cursor - 3][j] != EOS; j++)
                chunk[j] = names[cursor - 3][j];
            chunk[j] = EOS;
        }
        else if (cursor == 3)
        {
            for (j = 0; j < 7 && gSaveBlock2Ptr->playerName[j] != EOS; j++)
                chunk[j] = gSaveBlock2Ptr->playerName[j];
            chunk[j] = EOS;
        }
    }
    else
    {
        for (j = 0; j < 8; j++)
        {
            u16 at = (cursor - NPC_HEADER_CHUNKS) * 8 + j;
            u16 size = sizeof(struct Pokemon);
            u8 mon = at / size;

            if (mon < sNpcPlayerMons + sNpcEnemyMons)
            {
                bool8 enemy = mon >= sNpcPlayerMons;
                const u8 *src = RecordedBattle_GetSavedMon(enemy, enemy ? mon - sNpcPlayerMons : mon);

                chunk[j] = src[at % size];
            }
            else
            {
                u16 p = at - (sNpcPlayerMons + sNpcEnemyMons) * size;

                if (p < 24)
                {
                    u16 word = RemoteBattle_GetOwnPhraseWord(p / 12, (p % 12) / 2);

                    chunk[j] = (p & 1) ? word >> 8 : word & 0xFF;
                }
                else if (p < NPC_TAIL_BYTES)
                {
                    u8 which = (p - 24) / SPEECH_BYTES;
                    u8 k = (p - 24) % SPEECH_BYTES;
                    const u8 *text = BattleSetup_GetDefeatSpeech(which);

                    chunk[j] = k < sNpcSpeechLen[which] ? text[k] : EOS;
                }
            }
        }
    }
}

void RemoteSpectate_ResetSender(void)
{
    u8 i;

    for (i = 0; i < 4; i++)
        sLastMonValid[i] = FALSE;
    sRecentCount = 0;
    sNextSeq = 0;
    sLastJoin = 0;
    sLastInfoSent = 0;
    for (i = 0; i < 4; i++)
    {
        u8 j;

        for (j = 0; j < 6; j++)
            sRecSample[i][j] = 0;
    }
    sLastSample = 0;
    sSetupCursor = 0;
    for (i = 0; i < REMOTE_MAX_PLAYERS; i++)
    {
        u8 j;

        sWatchedUntil[i] = 0;
        sSetupDone[i] = FALSE;
        for (j = 0; j < 4; j++)
        {
            sRecSent[i][j] = 0;
            sPrevAck[i][j] = 0;
        }
    }
}

// Keeps what can be shown and drops anything that would wait for a button.
void RemoteSpectate_NoteText(const u8 *text)
{
    u8 tmp[LINE_MAX];
    u8 len = 0;
    u8 i;

    while (*text != EOS && len < LINE_MAX - 2)
    {
        u8 c = *text;

        if (c == EXT_CTRL_CODE_BEGIN)
        {
            u8 skip = GetExtCtrlCodeLength(text[1]);

            text++;
            text += skip != 0 ? skip : 1;
            continue;
        }
        if (c == CHAR_KEYPAD_ICON)
        {
            text += 2;
            continue;
        }
        if (c == CHAR_EXTRA_SYMBOL)
        {
            if (len < LINE_MAX - 3)
            {
                tmp[len++] = c;
                tmp[len++] = text[1];
            }
            text += 2;
            continue;
        }
        if (c == CHAR_PROMPT_SCROLL || c == CHAR_PROMPT_CLEAR || c == CHAR_NEWLINE)
        {
            if (len != 0 && tmp[len - 1] != CHAR_NEWLINE)
                tmp[len++] = CHAR_NEWLINE;
            text++;
            continue;
        }
        if (c >= 0xF7)
        {
            text++;
            continue;
        }
        tmp[len++] = c;
        text++;
    }
    while (len != 0 && tmp[len - 1] == CHAR_NEWLINE)
        len--;
    if (len == 0)
        return;
    tmp[len++] = EOS;

    if (sRecentCount != 0)
    {
        u8 last = sRecentCount - 1;

        if (sRecentLen[last] == len && SameBytes(sRecent[last], tmp, len))
            return;
    }
    if (sRecentCount == RECENT_LINES)
    {
        for (i = 1; i < RECENT_LINES; i++)
        {
            memcpy(sRecent[i - 1], sRecent[i], LINE_MAX);
            sRecentLen[i - 1] = sRecentLen[i];
            sRecentSeq[i - 1] = sRecentSeq[i];
            sRecentSent[i - 1] = sRecentSent[i];
        }
        sRecentCount--;
    }
    memcpy(sRecent[sRecentCount], tmp, len);
    sRecentLen[sRecentCount] = len;
    sRecentSeq[sRecentCount] = ++sNextSeq;
    sRecentSent[sRecentCount] = 0;
    sRecentCount++;
}

static void BuildMon(u8 battler, u8 *out)
{
    struct BattlePokemon *m = &gBattleMons[battler];
    u8 st = 0;

    memset(out, 0, 8);
    if (m->species == SPECIES_NONE || (m->hp == 0 && m->maxHP == 0))
        return;
    if (m->status1 & STATUS1_SLEEP)
        st = 1;
    else if (m->status1 & STATUS1_PSN_ANY)
        st = 2;
    else if (m->status1 & STATUS1_BURN)
        st = 3;
    else if (m->status1 & STATUS1_PARALYSIS)
        st = 4;
    else if (m->status1 & STATUS1_FREEZE)
        st = 5;
    out[0] = m->species & 0xFF;
    out[1] = m->species >> 8;
    out[2] = m->level;
    out[3] = m->hp & 0xFF;
    out[4] = m->hp >> 8;
    out[5] = m->maxHP & 0xFF;
    out[6] = m->maxHP >> 8;
    out[7] = st;
}

// Every frame of a versus battle.
void RemoteSpectate_BroadcastTick(void)
{
    u32 now = gMain.vblankCounter1;
    bool8 watched = FALSE;
    u8 w = 0;
    u8 i;

    // Watchers are served in turns: one message per frame, for one of them.
    for (i = 1; i <= REMOTE_MAX_PLAYERS; i++)
    {
        u8 cand = (sTurnSlot + i) % REMOTE_MAX_PLAYERS;

        if (sWatchedUntil[cand] != 0 && now < sWatchedUntil[cand])
        {
            if (!watched)
                w = cand;
            watched = TRUE;
        }
    }
    sTurnSlot = w;

    // Only what can no longer be taken back is sent: while the players are
    // still choosing, the newest bytes may still be cancelled.
    if (!BattleIsSelectingActions())
    {
        for (i = 0; i < 4; i++)
            sRecSample[i][0] = RecordedBattle_RecordSize(i);
    }
    if (now - sLastInfoSent >= (watched ? INFO_PERIOD_WATCHED : INFO_PERIOD_FRAMES))
    {
        u8 name[8];
        const u8 *opp = sNpcFight ? gTrainers[gTrainerBattleOpponent_A].trainerName : RemoteBattle_GetPartnerName();

        for (i = 0; i < 8; i++)
            name[i] = (opp != NULL && i < PLAYER_NAME_LENGTH) ? opp[i] : EOS;
        // the name ends with an end mark inside the 8 bytes
        for (i = 0, name[7] = EOS; i < 7; i++)
        {
            if (name[i] == EOS)
                break;
        }
        // a: 1 = fighting, plus the NPC trainer's number (high bits) so nobody else
        // starts a fight with the same trainer; b: its low byte.
        if (SpecSend(SUB_SPEC_INFO, 1 | (sNpcFight ? ((gTrainerBattleOpponent_A >> 8) << 1) : 0),
                     sNpcFight ? (gTrainerBattleOpponent_A & 0xFF) : 0, name))
        {
            sLastInfoSent = now;
            // the second trainer, when there are two different ones
            {
                u8 second[8] = {0};
                u16 other = (sNpcFight && (gBattleTypeFlags & BATTLE_TYPE_TWO_OPPONENTS) && !gRemoteSplitTrainer
                          && gTrainerBattleOpponent_B != gTrainerBattleOpponent_A) ? gTrainerBattleOpponent_B : 0;

                second[0] = other & 0xFF;
                second[1] = other >> 8;
                SpecSend(SUB_SPEC_INFOB, 1, 0, second);
            }
        }
        return;
    }
    if (!watched)
        return;

    for (i = 0; i < 4; i++)
    {
        u8 mon[8];

        BuildMon(i, mon);
        if (!sLastMonValid[i] || !SameBytes(mon, sLastMon[i], 8))
        {
            if (SpecSend(SUB_SPEC_MON, i, 0, mon))
            {
                memcpy(sLastMon[i], mon, 8);
                sLastMonValid[i] = TRUE;
            }
            return;
        }
    }
    if (!sSetupDone[w])
    {
        u8 chunk[8];
        u8 j;
        u8 idx = sSetupCursor;
        u8 needBit = 0xFF;

        // A watcher that says which pieces it lacks gets exactly those, first
        // one first; one that has not said anything gets the whole cycle.
        if (sNeedAt[w] != 0 && now - sNeedAt[w] < NEED_FRESH_FRAMES)
        {
            u8 bit;

            for (bit = 0; bit < 64; bit++)
            {
                if (sNeedMask[w][bit >> 3] & (1 << (bit & 7)))
                    break;
            }
            if (bit == 64)
                return;     // everything asked for was sent: wait for the next list
            if (sNeedFirst[w] + bit >= SetupTotal())
            {
                sNeedMask[w][bit >> 3] &= ~(1 << (bit & 7));
                return;
            }
            needBit = bit;
            idx = sNeedFirst[w] + bit;
        }

        if (sNpcFight)
        {
            if (sNpcPlayerMons == 0)
            {
                sNpcPlayerMons = CountSavedMons(FALSE);
                sNpcEnemyMons = CountSavedMons(TRUE);
                if (sNpcPlayerMons + sNpcEnemyMons > NPC_MAX_MONS)
                    sNpcEnemyMons = NPC_MAX_MONS - sNpcPlayerMons;
                sNpcSpeechLen[0] = SpeechLen(BattleSetup_GetDefeatSpeech(FALSE));
                sNpcSpeechLen[1] = SpeechLen(BattleSetup_GetDefeatSpeech(TRUE));
            }
            BuildNpcChunk(idx, chunk);
        }
        else if (idx == 0)
        {
            u32 seed = RemoteBattle_GetSeed();

            for (j = 0; j < 8; j++)
                chunk[j] = 0;
            chunk[0] = seed & 0xFF;
            chunk[1] = (seed >> 8) & 0xFF;
            chunk[2] = (seed >> 16) & 0xFF;
            chunk[3] = seed >> 24;
            chunk[4] = (RemoteBattle_IsMirroredVersus() ? 1 : 0)
                     | (gSaveBlock2Ptr->playerGender == FEMALE ? 2 : 0)
                     | (RemoteBattle_GetPartnerGender() == FEMALE ? 4 : 0);
            chunk[5] = PlayerLook_Pack();
            chunk[6] = RemoteBattle_GetVersusLook();
            chunk[7] = SETUP_CHUNKS;
        }
        else
        {
            for (j = 0; j < 8; j++)
            {
                u16 at = (idx - 1) * 8 + j;

                if (at < SETUP_MONS * sizeof(struct Pokemon))
                {
                    u8 mon = at / sizeof(struct Pokemon);
                    const u8 *src = RecordedBattle_GetSavedMon(mon >= 4, mon & 3);

                    chunk[j] = src[at % sizeof(struct Pokemon)];
                }
                else
                {
                    u8 p = at - SETUP_MONS * sizeof(struct Pokemon);
                    u16 word;

                    if (p < 24)
                        word = RemoteBattle_GetOppPhraseWord(p / 12, (p % 12) / 2);
                    else
                        word = RemoteBattle_GetOwnPhraseWord((p - 24) / 12, ((p - 24) % 12) / 2);

                    chunk[j] = (p & 1) ? word >> 8 : word & 0xFF;
                }
            }
        }
        if (SpecSend(SUB_SPEC_SETUP, idx, 0, chunk))
        {
            if (needBit != 0xFF)
                sNeedMask[w][needBit >> 3] &= ~(1 << (needBit & 7));
            else
                sSetupCursor = (sSetupCursor + 1) % SetupTotal();
        }
        return;
    }
    for (i = 0; i < 4; i++)
    {
        u16 stable = sRecSample[i][0];

        if (sRecSent[w][i] > stable)
            sRecSent[w][i] = stable;
        if (sRecSent[w][i] < stable)
        {
            u8 data[8];
            u8 n = stable - sRecSent[w][i];
            u8 j;

            if (n > 6)
                n = 6;
            data[0] = sRecSent[w][i] & 0xFF;
            data[1] = sRecSent[w][i] >> 8;
            for (j = 0; j < 6; j++)
                data[2 + j] = j < n ? RecordedBattle_RecordByte(i, sRecSent[w][i] + j) : 0;
            if (SpecSend(SUB_SPEC_REC, i, n, data))
                sRecSent[w][i] += n;
            return;
        }
    }
    for (i = 0; i < sRecentCount; i++)
    {
        u8 parts = (sRecentLen[i] + 7) / 8;

        if (sRecentSent[i] < parts)
        {
            u8 chunk[8];
            u8 j;

            for (j = 0; j < 8; j++)
            {
                u8 at = sRecentSent[i] * 8 + j;

                chunk[j] = at < sRecentLen[i] ? sRecent[i][at] : EOS;
            }
            if (SpecSend(SUB_SPEC_TEXT, sRecentSeq[i], sRecentSent[i], chunk))
                sRecentSent[i]++;
            return;
        }
    }
}

#define MAX_SPECTATORS 5       // everyone else in a 6-player room, less the other fighter

static void HandleJoin(u8 slot, const u8 *data)
{
    u32 now = gMain.vblankCounter1;
    u16 tag = data[0] | (data[1] << 8);
    u8 i;

    if (!RemoteSpectate_Active() || !gMain.inBattle)
        return;
    if (!TagIsMine(tag, FALSE))
        return;
    // Up to four spectators (the other players in a 6-player room), served in turns.
    if (sWatchedUntil[slot] == 0 || now >= sWatchedUntil[slot])
    {
        u8 active = 0;

        for (i = 0; i < REMOTE_MAX_PLAYERS; i++)
        {
            if (i != slot && sWatchedUntil[i] != 0 && now < sWatchedUntil[i])
                active++;
        }
        if (active >= (RemoteBattle_IsCoopFight() || gRemoteVersus ? MAX_SPECTATORS - 1 : MAX_SPECTATORS))
            return;
    }
    // A watcher that was away for a moment gets everything again.
    if (sWatchedUntil[slot] == 0 || now >= sWatchedUntil[slot])
    {
        for (i = 0; i < 4; i++)
            sLastMonValid[i] = FALSE;
        for (i = 0; i < RECENT_LINES; i++)
            sRecentSent[i] = 0;
        for (i = 0; i < 4; i++)
        {
            sRecSent[slot][i] = 0;
            sPrevAck[slot][i] = 0;
        }
        sSetupDone[slot] = FALSE;
        sNeedAt[slot] = 0;
    }
    sWatchedUntil[slot] = now + WATCHED_FRAMES;
    sLastJoin = now;
}

// ---------------------------------------------------------------------------
// Watcher side
// ---------------------------------------------------------------------------

struct ViewMon
{
    u16 species;
    u8 level;
    u8 status;
    u16 hp;
    u16 maxHp;
};

static EWRAM_DATA u32 sFightHeard[REMOTE_MAX_PLAYERS] = {0};
static EWRAM_DATA bool8 sWatching = FALSE;
static EWRAM_DATA u8 sWatchSlot = 0;
static EWRAM_DATA u8 sTargetName[PLAYER_NAME_LENGTH + 1] = {0};
static EWRAM_DATA u8 sOppName[PLAYER_NAME_LENGTH + 1] = {0};
static EWRAM_DATA struct ViewMon sView[4] = {0};
static EWRAM_DATA u8 sLines[VIEW_LINES][LINE_MAX] = {0};
static EWRAM_DATA u8 sLineSeq[VIEW_LINES] = {0};
static EWRAM_DATA u8 sLineCount = 0;
static EWRAM_DATA u8 sRxBuf[LINE_MAX] = {0};
static EWRAM_DATA u8 sRxSeq = 0;
static EWRAM_DATA u8 sRxNext = 0;
static EWRAM_DATA bool8 sRxActive = FALSE;
static EWRAM_DATA bool8 sDirty = FALSE;
static EWRAM_DATA bool8 sGotData = FALSE;
static EWRAM_DATA u32 sLastHeard = 0;
static EWRAM_DATA u8 sSetupMask[(SETUP_CHUNKS_MAX + 7) / 8] = {0};
static EWRAM_DATA u8 sSetupTotal = 0;
static EWRAM_DATA u8 sWatchEnv = 0;
static EWRAM_DATA u8 sWatchSpeech[2][SPEECH_BYTES] = {{0}};
static EWRAM_DATA u8 sSetupGot = 0;
static EWRAM_DATA bool8 sSetupReady = FALSE;
static EWRAM_DATA u16 sRecRecv[4] = {0};
static EWRAM_DATA bool8 sLaunched = FALSE;
static EWRAM_DATA bool8 sInBattleWatch = FALSE;
static EWRAM_DATA bool8 sQuit = FALSE;

static EWRAM_DATA u16 sFightTrainerB[REMOTE_MAX_PLAYERS] = {0};  // the second trainer of that fight, if there is one
static EWRAM_DATA u16 sFightTrainer[REMOTE_MAX_PLAYERS] = {0};   // NPC trainer each player is fighting (0 = none/unknown)

// Is another player fighting this NPC trainer right now? If so, sets up the
// "watch instead" question and returns TRUE.
bool8 RemoteSpectate_TrainerIsBusy(u16 trainerId)
{
    u8 slot;
    const u8 *name;

    if (trainerId == 0)
        return FALSE;
    for (slot = 0; slot < REMOTE_MAX_PLAYERS; slot++)
    {
        if ((sFightTrainer[slot] != trainerId && sFightTrainerB[slot] != trainerId) || !RemoteSpectate_IsFighting(slot))
            continue;
        name = RemoteBattle_GetNameOfSlot(slot);
        if (name == NULL)
            continue;
        StringCopy(gStringVar1, name);
        gSpecialVar_LastTalked = REMOTE_LOCAL_ID + slot;
        return TRUE;
    }
    return FALSE;
}

bool8 RemoteSpectate_IsFighting(u8 slot)
{
    if (slot >= REMOTE_MAX_PLAYERS || sFightHeard[slot] == 0)
        return FALSE;
    return gMain.vblankCounter1 - sFightHeard[slot] < FIGHT_FRESH_FRAMES;
}

static void AddLine(u8 seq)
{
    u8 i;

    for (i = 0; i < sLineCount; i++)
    {
        if (sLineSeq[i] == seq)
            return;
    }
    if (sLineCount == VIEW_LINES)
    {
        for (i = 1; i < VIEW_LINES; i++)
        {
            memcpy(sLines[i - 1], sLines[i], LINE_MAX);
            sLineSeq[i - 1] = sLineSeq[i];
        }
        sLineCount--;
    }
    memcpy(sLines[sLineCount], sRxBuf, LINE_MAX);
    sLineSeq[sLineCount] = seq;
    sLineCount++;
    sDirty = TRUE;
}

void RemoteSpectate_HandleRx(u8 slot, const struct RemoteEvent *event)
{
    const u8 *m = (const u8 *)event;
    u8 sub = m[1];
    u8 a = m[2];
    u8 b = m[3];
    const u8 *data = m + 4;
    u32 now = gMain.vblankCounter1;
    u8 i;

    if (slot >= REMOTE_MAX_PLAYERS)
        return;
    if (sub == SUB_SPEC_JOIN)
    {
        HandleJoin(slot, data);
        return;
    }
    if (sub == SUB_SPEC_NEED)
    {
        if (RemoteSpectate_Active() && gMain.inBattle && TagIsMine(b, TRUE))
        {
            sWatchedUntil[slot] = now + WATCHED_FRAMES;
            sNeedFirst[slot] = a;
            for (i = 0; i < 8; i++)
                sNeedMask[slot][i] = data[i];
            sNeedAt[slot] = now | 1;
        }
        return;
    }
    if (sub == SUB_SPEC_ACK)
    {
        if (RemoteSpectate_Active() && gMain.inBattle && TagIsMine(b, TRUE))
        {
            sWatchedUntil[slot] = now + WATCHED_FRAMES;
            if (a != 0)
                sSetupDone[slot] = TRUE;
            for (i = 0; i < 4; i++)
            {
                u16 got = data[i * 2] | (data[i * 2 + 1] << 8);

                // The same number twice in a row, and short of what was sent: lost on the way.
                if (got < sRecSent[slot][i] && got == sPrevAck[slot][i])
                    sRecSent[slot][i] = got;
                sPrevAck[slot][i] = got;
            }
        }
        return;
    }
    if (sub == SUB_SPEC_INFOB)
    {
        sFightTrainerB[slot] = data[0] | (data[1] << 8);
        return;
    }
    if (sub == SUB_SPEC_INFO)
    {
        sFightHeard[slot] = a != 0 ? (now | 1) : 0;
        sFightTrainer[slot] = (a & 1) ? (((a >> 1) << 8) | b) : 0;
        if (sWatching && slot == sWatchSlot)
        {
            for (i = 0; i < PLAYER_NAME_LENGTH; i++)
                sOppName[i] = i < 8 ? data[i] : EOS;
            sOppName[PLAYER_NAME_LENGTH] = EOS;
            sLastHeard = now;
            sDirty = TRUE;
        }
        return;
    }
    if (!sWatching || slot != sWatchSlot)
        return;
    sLastHeard = now;
    if (sub == SUB_SPEC_SETUP)
    {
        u8 *buf = RemoteSocial_ScratchBuffer();

        if (a < SETUP_CHUNKS_MAX && !(sSetupMask[a / 8] & (1 << (a % 8))))
        {
            for (i = 0; i < 8; i++)
                buf[a * 8 + i] = data[i];
            sSetupMask[a / 8] |= 1 << (a % 8);
            sSetupGot++;
            if ((sSetupGot & 7) == 0)
                sDirty = TRUE;
            if (a == 0 && data[7] != 0 && data[7] <= SETUP_CHUNKS_MAX)
                sSetupTotal = data[7];
            if ((sSetupMask[0] & 1) && sSetupGot >= sSetupTotal)
                sSetupReady = TRUE;
        }
        return;
    }
    if (sub == SUB_SPEC_REC)
    {
        u16 pos = data[0] | (data[1] << 8);

        if (a < 4 && b <= 6 && pos == sRecRecv[a])
        {
            for (i = 0; i < b; i++)
                RecordedBattle_LivePut(a, pos + i, data[2 + i]);
            sRecRecv[a] += b;
        }
        return;
    }
    if (sub == SUB_SPEC_MON)
    {
        if (a < 4)
        {
            sView[a].species = data[0] | (data[1] << 8);
            sView[a].level = data[2];
            sView[a].hp = data[3] | (data[4] << 8);
            sView[a].maxHp = data[5] | (data[6] << 8);
            sView[a].status = data[7];
            sGotData = TRUE;
            sDirty = TRUE;
        }
    }
    else if (sub == SUB_SPEC_TEXT)
    {
        if (b == 0)
        {
            sRxSeq = a;
            sRxNext = 0;
            sRxActive = TRUE;
        }
        if (!sRxActive || a != sRxSeq || b != sRxNext || b >= LINE_PARTS)
        {
            sRxActive = FALSE;
            return;
        }
        for (i = 0; i < 8; i++)
            sRxBuf[b * 8 + i] = data[i];
        sRxNext++;
        for (i = 0; i < 8; i++)
        {
            if (data[i] == EOS)
            {
                sRxActive = FALSE;
                AddLine(sRxSeq);
                sGotData = TRUE;
                break;
            }
        }
        if (sRxActive && sRxNext >= LINE_PARTS)
            sRxActive = FALSE;
    }
}

// ---------------------------------------------------------------------------
// The screen
// ---------------------------------------------------------------------------

#define COL_BG      0
#define COL_TEXT    1
#define COL_SHADOW  2
#define COL_GREEN   4
#define COL_YELLOW  5
#define COL_RED     6
#define COL_BAR_BG  7

static const struct BgTemplate sSpecBgTemplates[] =
{
    {
        .bg = 0,
        .charBaseIndex = 0,
        .mapBaseIndex = 31,
        .screenSize = 0,
        .paletteMode = 0,
        .priority = 0,
        .baseTile = 0,
    },
};

static const struct WindowTemplate sSpecWindows[] =
{
    {
        .bg = 0,
        .tilemapLeft = 0,
        .tilemapTop = 0,
        .width = 30,
        .height = 20,
        .paletteNum = 15,
        .baseBlock = 1,
    },
    DUMMY_WIN_TEMPLATE
};

static const u16 sSpecPalette[16] =
{
    RGB(31, 31, 31),    // 0 background
    RGB(2, 2, 3),       // 1 text
    RGB(20, 20, 22),    // 2 shadow
    RGB(10, 10, 12),    // 3
    RGB(6, 24, 8),      // 4 green
    RGB(28, 24, 4),     // 5 yellow
    RGB(28, 6, 6),      // 6 red
    RGB(24, 24, 25),    // 7 bar background
};

static const u8 sText_Watching[] = _("Watching ");
static const u8 sText_StopHint[] = _("B: Stop");
static const u8 sText_Lv[] = _("Lv");
static const u8 sText_Slash[] = _("/");
static const u8 sText_Waiting[] = _("Getting the battle ready...");
static const u8 sText_Over[] = _("The battle is over.");
static const u8 sText_NoStart[] = _("Could not join the battle.");
static const u8 sText_Slp[] = _("SLP");
static const u8 sText_Psn[] = _("PSN");
static const u8 sText_Brn[] = _("BRN");
static const u8 sText_Par[] = _("PAR");
static const u8 sText_Frz[] = _("FRZ");

static EWRAM_DATA u8 *sTilemap = NULL;
static EWRAM_DATA u8 sState = 0;
static EWRAM_DATA u32 sLastJoinSent = 0;
static EWRAM_DATA u32 sOverAt = 0;
static EWRAM_DATA bool8 sOver = FALSE;

static void SpecVBlank(void)
{
    LoadOam();
    ProcessSpriteCopyRequests();
    TransferPlttBuffer();
}

static void PrintAt(const u8 *text, u16 x, u16 y)
{
    u8 color[3] = { COL_BG, COL_TEXT, COL_SHADOW };

    AddTextPrinterParameterized4(0, FONT_NORMAL, x, y, 0, 0, color, 0, text);
}

#define CARD_W      120

static EWRAM_DATA u8 sIconSprite[4] = {0};
static EWRAM_DATA u16 sIconSpecies[4] = {0};

static void ClearIcons(void)
{
    u8 i;

    for (i = 0; i < 4; i++)
    {
        if (sIconSpecies[i] != SPECIES_NONE)
            FreeAndDestroyMonIconSprite(&gSprites[sIconSprite[i]]);
        sIconSpecies[i] = SPECIES_NONE;
    }
}

// One Pokemon of the teams page: its icon, name, level, condition and HP bar.
static void DrawMonCard(u8 battler, u8 column, u16 y, bool8 own)
{
    const struct ViewMon *v = &sView[battler];
    u16 x = column * CARD_W;
    u8 buf[24];
    u8 *p;
    u16 fill;
    u8 color;

    if (v->species != sIconSpecies[battler])
    {
        if (sIconSpecies[battler] != SPECIES_NONE)
            FreeAndDestroyMonIconSprite(&gSprites[sIconSprite[battler]]);
        sIconSpecies[battler] = SPECIES_NONE;
        if (v->species != SPECIES_NONE)
        {
            sIconSprite[battler] = CreateMonIconNoPersonality(v->species, SpriteCB_MonIcon, x + 16, y + 16, 0, FALSE);
            sIconSpecies[battler] = v->species;
        }
    }
    if (v->species == SPECIES_NONE)
        return;
    PrintAt(gSpeciesNames[v->species], x + 34, y);
    p = StringCopy(buf, sText_Lv);
    p = ConvertIntToDecimalStringN(p, v->level, STR_CONV_MODE_LEFT_ALIGN, 3);
    switch (v->status)
    {
    case 1: StringCopy(p, sText_Slp); break;
    case 2: StringCopy(p, sText_Psn); break;
    case 3: StringCopy(p, sText_Brn); break;
    case 4: StringCopy(p, sText_Par); break;
    case 5: StringCopy(p, sText_Frz); break;
    }
    PrintAt(buf, x + 34, y + 12);
    FillWindowPixelRect(0, PIXEL_FILL(COL_BAR_BG), x + 34, y + 27, 40, 6);
    fill = v->maxHp != 0 ? (v->hp * 40) / v->maxHp : 0;
    if (fill == 0 && v->hp != 0)
        fill = 1;
    if (fill * 2 > 40)
        color = COL_GREEN;
    else if (fill * 5 > 40)
        color = COL_YELLOW;
    else
        color = COL_RED;
    if (fill != 0)
        FillWindowPixelRect(0, PIXEL_FILL(color), x + 34, y + 27, fill, 6);
    if (own)
    {
        p = ConvertIntToDecimalStringN(buf, v->hp, STR_CONV_MODE_LEFT_ALIGN, 3);
        p = StringCopy(p, sText_Slash);
        ConvertIntToDecimalStringN(p, v->maxHp, STR_CONV_MODE_LEFT_ALIGN, 3);
        PrintAt(buf, x + 78, y + 24);
    }
}

static void Redraw(void)
{
    u8 buf[40];
    u8 *p;

    FillWindowPixelBuffer(0, PIXEL_FILL(COL_BG));
    p = StringCopy(buf, sText_Watching);
    StringCopy(p, sTargetName);
    PrintAt(buf, 0, 0);
    PrintAt(sText_StopHint, 190, 0);

    PrintAt(sOppName, 0, 20);
    DrawMonCard(1, 0, 36, FALSE);
    DrawMonCard(3, 1, 36, FALSE);
    FillWindowPixelRect(0, PIXEL_FILL(COL_SHADOW), 0, 74, 240, 1);
    PrintAt(sTargetName, 0, 80);
    DrawMonCard(0, 0, 96, TRUE);
    DrawMonCard(2, 1, 96, TRUE);
    FillWindowPixelRect(0, PIXEL_FILL(COL_SHADOW), 0, 132, 240, 1);
    if (sOver)
        PrintAt(sSetupGot == 0 ? sText_NoStart : sText_Over, 0, 136);
    else if (sLineCount != 0)
        PrintAt(sLines[sLineCount - 1], 0, 136);
    else
    {
        u8 *q = StringCopy(buf, sText_Waiting);

        if (sSetupTotal != 0 && sSetupGot != 0)
        {
            q = ConvertIntToDecimalStringN(q, (sSetupGot * 100) / sSetupTotal, STR_CONV_MODE_LEFT_ALIGN, 3);
            *q++ = CHAR_PERCENT;
            *q = EOS;
        }
        PrintAt(buf, 0, 136);
    }
    CopyWindowToVram(0, COPYWIN_FULL);
    sDirty = FALSE;
}

static EWRAM_DATA bool8 sAckDue = FALSE;
static EWRAM_DATA u8 sSavedName[PLAYER_NAME_LENGTH + 1] = {0};
static EWRAM_DATA bool8 sOneOpponent = FALSE;
static EWRAM_DATA u32 sSavedMoney = 0;   // watching a fight pays nothing
static EWRAM_DATA u8 sSavedGender = 0;
static EWRAM_DATA u8 sOppLook = 0;

bool8 RemoteSpectate_IsWatching(void)
{
    return sInBattleWatch;
}

static EWRAM_DATA u8 sSide0Look = 0;

u8 RemoteSpectate_Side0Look(void)
{
    return sSide0Look;
}

u8 RemoteSpectate_OppLook(void)
{
    return sOppLook;
}

static void SendJoin(void)
{
    u8 data[8] = {0};
    u16 tag = NameTagOf(sTargetName);

    data[0] = tag & 0xFF;
    data[1] = tag >> 8;
    SpecSend(SUB_SPEC_JOIN, 0, 0, data);
}

static bool8 SendAck(void)
{
    u8 data[8];
    u8 i;

    for (i = 0; i < 4; i++)
    {
        data[i * 2] = sRecRecv[i] & 0xFF;
        data[i * 2 + 1] = sRecRecv[i] >> 8;
    }
    return SpecSend(SUB_SPEC_ACK, sSetupReady ? 1 : 0, NameTagOf(sTargetName) & 0xFF, data);
}

static EWRAM_DATA u32 sLastNeedSent = 0;
static EWRAM_DATA u32 sLastAckSent = 0;

// The setup pieces still missing, as a list the fighter answers exactly.
static bool8 SendNeed(void)
{
    u8 data[8] = {0};
    u8 first = 0xFF;
    u8 i;

    for (i = 0; i < sSetupTotal; i++)
    {
        if (!(sSetupMask[i / 8] & (1 << (i % 8))))
        {
            first = i;
            break;
        }
    }
    if (first == 0xFF)
        return TRUE;
    for (i = 0; i < 64 && first + i < sSetupTotal; i++)
    {
        u8 at = first + i;

        if (!(sSetupMask[at / 8] & (1 << (at % 8))))
            data[i >> 3] |= 1 << (i & 7);
    }
    return SpecSend(SUB_SPEC_NEED, first, NameTagOf(sTargetName) & 0xFF, data);
}

// Tells the fighters somebody is watching, what setup is still missing and
// what has arrived of the replay. One message per frame at most.
static void SendHeartbeats(u32 now)
{
    if (now - sLastJoinSent >= (sSetupReady ? JOIN_PERIOD_FRAMES : JOIN_PERIOD_LOADING))
    {
        SendJoin();
        sLastJoinSent = now;
    }
    else if (!sSetupReady && now - sLastNeedSent >= NEED_PERIOD_FRAMES)
    {
        if (SendNeed())
            sLastNeedSent = now;
    }
    else if (now - sLastAckSent >= ACK_PERIOD_FRAMES)
    {
        if (SendAck())
            sLastAckSent = now;
    }
}

static void CB2_SpectateDone(void)
{
    u8 i;

    sInBattleWatch = FALSE;
    sLaunched = FALSE;
    sWatching = FALSE;
    RecordedBattle_LiveEnd();
    RemoteBattle_SetSpectateMirror(FALSE);
    gRemoteVersus = FALSE;
    gRemoteBattleActive = FALSE;
    BattleSetup_SetDefeatSpeech(NULL, NULL);
    for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        gSaveBlock2Ptr->playerName[i] = sSavedName[i];
    gSaveBlock2Ptr->playerGender = sSavedGender;
    SetMoney(&gSaveBlock1Ptr->money, sSavedMoney);
    gHitMarker &= ~HITMARKER_NO_ANIMATIONS;
    LoadPlayerParty();
    CalculatePlayerPartyCount();
    gBattleTypeFlags = 0;
    gTrainerBattleOpponent_A = 0;
    gTrainerBattleOpponent_B = 0;
    SetMainCallback2(CB2_ReturnToFieldContinueScriptPlayMapMusic);
}

// A fight against the game's trainers: the same replay, with the real
// trainers, battle type and teams the fighter had.
static void LaunchNpcBattle(const u8 *buf)
{
    u32 seed = buf[0] | (buf[1] << 8) | (buf[2] << 16) | ((u32)buf[3] << 24);
    u32 flags = buf[8] | (buf[9] << 8) | (buf[10] << 16) | ((u32)buf[11] << 24);
    u8 playerMons = buf[17] > PARTY_SIZE ? PARTY_SIZE : buf[17];
    u8 enemyMons = buf[18] > PARTY_SIZE ? PARTY_SIZE : buf[18];
    u8 i;
    u16 j;

    RemoteBattle_SetSpectateMirror(FALSE);
    for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        sSavedName[i] = gSaveBlock2Ptr->playerName[i];
    sSavedGender = gSaveBlock2Ptr->playerGender;
    sSavedMoney = GetMoney(&gSaveBlock1Ptr->money);
    for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        gSaveBlock2Ptr->playerName[i] = sTargetName[i];
    gSaveBlock2Ptr->playerGender = (buf[4] & 2) ? FEMALE : MALE;
    gLinkPlayers[0].gender = gSaveBlock2Ptr->playerGender;
    gRecordedBattleMultiplayerId = 0;
    sOppLook = 0;
    sSide0Look = buf[5];
    sWatchEnv = buf[16];
    sOneOpponent = buf[19] != 0;
    gRemoteVersus = FALSE;
    if (buf[4] & 16)
    {
        // A fight with a partner: both players are on this side, the one who
        // asked on the left. Their names come in the header.
        u8 partner[PLAYER_NAME_LENGTH + 1];

        for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        {
            gSaveBlock2Ptr->playerName[i] = i < 8 ? buf[24 + i] : EOS;
            partner[i] = i < 8 ? buf[32 + i] : EOS;
        }
        partner[PLAYER_NAME_LENGTH] = EOS;
        gSaveBlock2Ptr->playerName[PLAYER_NAME_LENGTH] = EOS;
        gLinkPlayers[1].gender = (buf[4] & 4) ? FEMALE : MALE;
        RemoteBattle_SetSpectatePartner(partner, gLinkPlayers[1].gender, buf[6]);
        gRemoteBattleActive = TRUE;
        gPartnerTrainerId = TRAINER_STEVEN_PARTNER;
        sOppLook = 0;
    }
    SavePlayerParty();
    ZeroPlayerPartyMons();
    ZeroEnemyPartyMons();
    for (i = 0; i < playerMons; i++)
    {
        u8 *mine = (u8 *)&gPlayerParty[i];

        for (j = 0; j < sizeof(struct Pokemon); j++)
            mine[j] = buf[NPC_HEADER_BYTES + i * sizeof(struct Pokemon) + j];
    }
    for (i = 0; i < enemyMons; i++)
    {
        u8 *theirs = (u8 *)&gEnemyParty[i];

        for (j = 0; j < sizeof(struct Pokemon); j++)
            theirs[j] = buf[NPC_HEADER_BYTES + (playerMons + i) * sizeof(struct Pokemon) + j];
    }
    CalculatePlayerPartyCount();
    CalculateEnemyPartyCount();
    {
        u16 tail = NPC_HEADER_BYTES + (playerMons + enemyMons) * sizeof(struct Pokemon);

        for (i = 0; i < 2; i++)
        {
            for (j = 0; j < 6; j++)
                RemoteBattle_SetSpectateOwnPhrase(i, j, buf[tail + i * 12 + j * 2] | (buf[tail + i * 12 + j * 2 + 1] << 8));
            for (j = 0; j < SPEECH_BYTES; j++)
                sWatchSpeech[i][j] = buf[tail + 24 + i * SPEECH_BYTES + j];
            sWatchSpeech[i][SPEECH_BYTES - 1] = EOS;
        }
        BattleSetup_SetDefeatSpeech(sWatchSpeech[0], sWatchSpeech[1]);
    }
    gRecordedBattleRngSeed = seed;
    gTrainerBattleOpponent_A = buf[12] | (buf[13] << 8);
    gTrainerBattleOpponent_B = buf[14] | (buf[15] << 8);
    gBattleTypeFlags = (flags & ~(BATTLE_TYPE_LINK | BATTLE_TYPE_LINK_IN_BATTLE)) | BATTLE_TYPE_RECORDED;
    gPreBattleCallback1 = gMain.callback1;
    gMain.savedCallback = CB2_SpectateDone;
    sLaunched = TRUE;
    sInBattleWatch = TRUE;
    sQuit = FALSE;
    sLastHeard = gMain.vblankCounter1;
    FreeAllWindowBuffers();
    Free(sTilemap);
    sTilemap = NULL;
    SetMainCallback2(CB2_InitBattle);
}

bool8 RemoteSpectate_OneOpponent(void)
{
    return sOneOpponent;
}

u8 RemoteSpectate_WatchEnv(void)
{
    return sWatchEnv;
}

// Everything needed has arrived: play the battle from its start, the same
// way a recorded battle is played back. The recorded actions keep arriving
// while it runs; the controllers wait whenever they have caught up.
static void LaunchBattle(void)
{
    u8 *buf = RemoteSocial_ScratchBuffer();
    u32 seed = buf[0] | (buf[1] << 8) | (buf[2] << 16) | ((u32)buf[3] << 24);
    u8 i;
    u16 j;

    ClearIcons();
    FreeMonIconPalettes();
    sOneOpponent = FALSE;
    if (buf[4] & 8)
    {
        LaunchNpcBattle(buf);
        return;
    }
    RemoteBattle_SetSpectateMirror((buf[4] & 1) != 0);
    // The battle is shown as the watched player's: their name and looks stand
    // in for this player's until it is over.
    for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        sSavedName[i] = gSaveBlock2Ptr->playerName[i];
    sSavedGender = gSaveBlock2Ptr->playerGender;
    sSavedMoney = GetMoney(&gSaveBlock1Ptr->money);
    for (i = 0; i < PLAYER_NAME_LENGTH + 1; i++)
        gSaveBlock2Ptr->playerName[i] = sTargetName[i];
    gSaveBlock2Ptr->playerGender = (buf[4] & 2) ? FEMALE : MALE;
    gLinkPlayers[0].gender = gSaveBlock2Ptr->playerGender;
    gLinkPlayers[1].gender = (buf[4] & 4) ? FEMALE : MALE;
    gRecordedBattleMultiplayerId = 0;
    sOppLook = buf[6];
    sSide0Look = buf[5];
    for (i = 0; i < 2; i++)
    {
        for (j = 0; j < 6; j++)
        {
            u16 at = 8 + SETUP_MONS * sizeof(struct Pokemon) + i * 12 + j * 2;

            RemoteBattle_SetSpectatePhrase(i, j, buf[at] | (buf[at + 1] << 8));
            RemoteBattle_SetSpectateOwnPhrase(i, j, buf[at + 24] | (buf[at + 25] << 8));
        }
    }
    RemoteBattle_SetSpectatePartner(sOppName, gLinkPlayers[1].gender, buf[6]);
    gRemoteVersus = TRUE;
    SavePlayerParty();
    ZeroPlayerPartyMons();
    ZeroEnemyPartyMons();
    for (i = 0; i < 4; i++)
    {
        u8 *mine = (u8 *)&gPlayerParty[i];
        u8 *theirs = (u8 *)&gEnemyParty[i];

        for (j = 0; j < sizeof(struct Pokemon); j++)
        {
            mine[j] = buf[8 + i * sizeof(struct Pokemon) + j];
            theirs[j] = buf[8 + (4 + i) * sizeof(struct Pokemon) + j];
        }
    }
    CalculatePlayerPartyCount();
    gRecordedBattleRngSeed = seed;
    gTrainerBattleOpponent_A = TRAINER_SAWYER_1;
    gTrainerBattleOpponent_B = 0;
    gBattleTypeFlags = BATTLE_TYPE_TRAINER | BATTLE_TYPE_RECORDED;
    {
        u8 mineCount = 0, theirCount = 0;

        for (i = 0; i < 4; i++)
        {
            mineCount += GetMonData(&gPlayerParty[i], MON_DATA_SPECIES) != SPECIES_NONE;
            theirCount += GetMonData(&gEnemyParty[i], MON_DATA_SPECIES) != SPECIES_NONE;
        }
        if (RemoteBattle_VersusIsDouble(mineCount, theirCount))
            gBattleTypeFlags |= BATTLE_TYPE_DOUBLE;
    }
    gPreBattleCallback1 = gMain.callback1;
    gMain.savedCallback = CB2_SpectateDone;
    sLaunched = TRUE;
    sInBattleWatch = TRUE;
    sQuit = FALSE;
    sLastHeard = gMain.vblankCounter1;
    FreeAllWindowBuffers();
    Free(sTilemap);
    sTilemap = NULL;
    SetMainCallback2(CB2_InitBattle);
}

static EWRAM_DATA u16 sStarveFrames = 0;

u8 RemoteSpectate_FrameHook(void)
{
    u32 now = gMain.vblankCounter1;

    if (!sInBattleWatch)
        return 0;
    RemoteSio_Tick();
    RemotePlayer_DrainBattleRx();
    SendHeartbeats(now);
    if (now - sLastHeard >= 600)
        sQuit = TRUE;       // the fighter has gone quiet for 10 s
    // The replay always runs from the first turn at normal speed.
    // B leaves it for good.
    if (JOY_NEW(B_BUTTON))
        sQuit = TRUE;
    // Caught up with the fight: wait for the next choice, say so after a
    // moment, and carry on when it arrives.
    if (RecordedBattle_LiveTakeStarved())
    {
        if (sStarveFrames < 0xFFFF)
            sStarveFrames++;
        if (sStarveFrames >= 30)
            RemoteBattle_SpectatorWaiting(TRUE);
    }
    else
    {
        sStarveFrames = 0;
        RemoteBattle_SpectatorWaiting(FALSE);
    }
    return 0;
}

bool8 RemoteSpectate_WantsQuit(void)
{
    return sInBattleWatch && sQuit;
}

static void CB2_Spectate(void)
{
    u32 now = gMain.vblankCounter1;

    switch (sState)
    {
    case 0:
        SetVBlankCallback(NULL);
        SetGpuReg(REG_OFFSET_DISPCNT, 0);
        ResetPaletteFade();
        ResetSpriteData();
        ResetTasks();
        {
            u8 k;

            for (k = 0; k < 4; k++)
                sIconSpecies[k] = SPECIES_NONE;
        }
        // The icons find their colours at palette slots 0 to 2: nothing else
        // may hold a sprite palette when they are loaded.
        FreeAllSpritePalettes();
        LoadMonIconPalettes();
        ResetBgsAndClearDma3BusyFlags(0);
        InitBgsFromTemplates(0, sSpecBgTemplates, ARRAY_COUNT(sSpecBgTemplates));
        sTilemap = Alloc(BG_SCREEN_SIZE);
        memset(sTilemap, 0, BG_SCREEN_SIZE);
        SetBgTilemapBuffer(0, sTilemap);
        InitWindows(sSpecWindows);
        DeactivateAllTextPrinters();
        LoadPalette(sSpecPalette, BG_PLTT_ID(0), sizeof(sSpecPalette));
        LoadPalette(sSpecPalette, BG_PLTT_ID(15), sizeof(sSpecPalette));
        PutWindowTilemap(0);
        sOver = FALSE;
        sLastHeard = now;
        Redraw();
        ShowBg(0);
        BeginNormalPaletteFade(PALETTES_ALL, 0, 16, 0, RGB_BLACK);
        SetVBlankCallback(SpecVBlank);
        SetGpuReg(REG_OFFSET_DISPCNT, DISPCNT_OBJ_ON | DISPCNT_OBJ_1D_MAP);
        sState = 1;
        break;
    case 1:
        RemoteSio_Tick();
        RemotePlayer_DrainBattleRx();
        UpdatePaletteFade();
        if (!gPaletteFade.active)
            sState = 2;
        break;
    case 2:
        RemoteSio_Tick();
        RemotePlayer_DrainBattleRx();
        SendHeartbeats(now);
        if ((now & 63) == 0)
        {
            u8 d[8] = {0};
            u32 quiet = (now - sLastHeard) / 60;

            d[0] = sSetupGot;
            d[1] = sSetupTotal;
            d[2] = sGotData;
            d[3] = sSetupReady;
            d[4] = quiet > 255 ? 255 : quiet;
            d[5] = sOver;
            RemoteSocial_SendDebug(0xF3, sState, d);
        }
        if (sSetupReady && !sOver)
        {
            LaunchBattle();
            return;
        }
        if (!sOver && now - sLastHeard >= LOST_FRAMES)
        {
            sOver = TRUE;
            sOverAt = now;
            sDirty = TRUE;
        }
        if (sDirty)
            Redraw();
        if (JOY_NEW(B_BUTTON) || (sOver && now - sOverAt >= OVER_SHOW_FRAMES))
        {
            BeginNormalPaletteFade(PALETTES_ALL, 0, 0, 16, RGB_BLACK);
            sState = 3;
        }
        break;
    case 3:
        RemoteSio_Tick();
        RemotePlayer_DrainBattleRx();
        UpdatePaletteFade();
        if (!gPaletteFade.active)
        {
            sWatching = FALSE;
            ClearIcons();
            FreeMonIconPalettes();
            RecordedBattle_LiveEnd();
            FreeAllWindowBuffers();
            Free(sTilemap);
            sTilemap = NULL;
            SetMainCallback2(CB2_ReturnToFieldContinueScriptPlayMapMusic);
        }
        break;
    }
    RunTasks();
    AnimateSprites();
    BuildOamBuffer();
}

// The script waits right after the special, so it can only be resumed a frame later.
static void Task_ResumeScript(u8 taskId)
{
    DestroyTask(taskId);
    ScriptContext_Enable();
}

void RemoteSpectate_Start(void)
{
    u8 slot = gSpecialVar_LastTalked - REMOTE_LOCAL_ID;
    const u8 *name = slot < REMOTE_MAX_PLAYERS ? RemoteBattle_GetNameOfSlot(slot) : NULL;
    u8 i;

    if (slot >= REMOTE_MAX_PLAYERS)
    {
        CreateTask(Task_ResumeScript, 80);
        return;
    }
    {
        u8 d[8] = {0};

        d[0] = name != NULL;
        RemoteSocial_SendDebug(0xF2, slot, d);
    }
    // Their team need not have arrived: the fight brings its own names.
    if (name == NULL)
        name = gText_Friend;
    sWatchSlot = slot;
    for (i = 0; i < PLAYER_NAME_LENGTH; i++)
        sTargetName[i] = name[i];
    sTargetName[PLAYER_NAME_LENGTH] = EOS;
    sOppName[0] = EOS;
    memset(sView, 0, sizeof(sView));
    sLineCount = 0;
    sRxActive = FALSE;
    sGotData = FALSE;
    sDirty = TRUE;
    sWatching = TRUE;
    sLastJoinSent = 0;
    sLastNeedSent = 0;
    sLastAckSent = 0;
    sAckDue = FALSE;
    for (i = 0; i < 4; i++)
        sRecRecv[i] = 0;
    for (i = 0; i < sizeof(sSetupMask); i++)
        sSetupMask[i] = 0;
    sSetupGot = 0;
    sSetupTotal = SETUP_CHUNKS;
    sWatchEnv = BATTLE_ENVIRONMENT_BUILDING;
    sSetupReady = FALSE;
    sLaunched = FALSE;
    sInBattleWatch = FALSE;
    RecordedBattle_LiveBegin();
    sState = 0;
    PlayBGM(MUS_VS_TRAINER);
    SetMainCallback2(CB2_Spectate);
}
