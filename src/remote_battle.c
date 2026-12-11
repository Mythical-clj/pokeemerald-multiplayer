#include "global.h"
#include "battle.h"
#include "money.h"
#include "battle_setup.h"
#include "battle_message.h"
#include "battle_tower.h"
#include "easy_chat.h"
#include "data.h"
#include "load_save.h"
#include "main.h"
#include "map_name_popup.h"
#include "menu.h"
#include "text.h"
#include "window.h"
#include "pokemon.h"
#include "player_look.h"
#include "remote_battle.h"
#include "remote_player.h"
#include "remote_sio.h"
#include "remote_social.h"
#include "remote_spectate.h"
#include "recorded_battle.h"
#include "battle_transition.h"
#include "constants/opponents.h"
#include "overworld.h"
#include "field_player_avatar.h"
#include "random.h"
#include "script.h"
#include "sound.h"
#include "constants/songs.h"
#include "string_util.h"
#include "constants/battle.h"
#include "constants/characters.h"
#include "constants/opponents.h"
#include "constants/pokemon.h"
#include "constants/species.h"
#include "constants/trainers.h"

static void CB2_RemoteBattleDone(void);

// ---------------------------------------------------------------------------
// Wire format. Both kinds keep the map in bytes 4-5 like every other event,
// because the sync project's relay and client look there.
// ---------------------------------------------------------------------------

#define TEAM_SIZE           3       // co-op: each player brings three
#define SEND_SIZE           4       // what is sent: versus doubles uses four
#define TEAM_BYTES          (SEND_SIZE * sizeof(struct Pokemon))   // 400
#define NAME_BYTES          8
#define PHRASE_WORDS        EASY_CHAT_BATTLE_WORDS_COUNT   // 6 words per phrase
#define PHRASE_COUNT        3                              // start, won, lost
#define PHRASE_BYTES        (PHRASE_COUNT * PHRASE_WORDS * 2)
#define PAYLOAD_BYTES       (TEAM_BYTES + NAME_BYTES + PHRASE_BYTES)
#define CHUNK_BYTES         6
#define CHUNK_COUNT         ((PAYLOAD_BYTES + CHUNK_BYTES - 1) / CHUNK_BYTES)

#define CHUNK_PERIOD_FRAMES     12      // steady state: one chunk per 12 frames (the narrow link is for walking; a late arrival is caught within about 15 s)
#define CHUNK_BURST_FRAMES      2       // after a change: one chunk per 2 frames, a full cycle in about 2.5 s
#define CHUNK_BURST_CYCLES      3       // how many cycles are sent that fast
#define STAGE_IDLE_FRAMES       1800    // an unfinished team nobody is still sending is dropped (30 s: the client repeats a chunk only every ~20 s, so gaps of several seconds are normal)
#define REFRESH_PERIOD_FRAMES   30      // how often the local team is read again
#define PARTNER_MAX_DISTANCE    12      // tiles (Manhattan) between the players: anyone on screen (a remote sprite only exists in view)

#define AWARD_MAX               6
#define AWARD_SENDS             10
#define AWARD_PERIOD_FRAMES     90
#define SEEN_AWARDS             8

#define CHOICE_RING             8
#define CHOICE_RESEND_FRAMES    10
#define SYNC_PERIOD_FRAMES      15
#define START_RESEND_FRAMES     20
#define START_TIMEOUT_FRAMES    1200    // 20 s before the game plays the partner
#define NEAR_TIMEOUT_FRAMES     1500    // 25 s for the other player to come within range
#define GUEST_ACCEPT_FRAMES     150     // acks sent before the guest's battle starts
#define GUEST_PENDING_FRAMES    1200     // how long the guest waits for a moment to join
#define INVITE_FRAMES           600      // 10 s to answer "Join?" (the host waits 20 s)
#define REMOTE_WAIT_FRAMES      5400    // (kept for reference) old fixed wait
#define LINK_DEAD_FRAMES        7200    // nothing heard from the other game for 2 minutes: contact lost, the AI takes over
#define DEADLOCK_FRAMES         7200    // both games wait for each other, all acked, for 2 minutes
#define LINK_QUIET_FRAMES       600     // 10 s without news: say so on screen

#define ROLE_NONE   0
#define ROLE_HOST   1
#define ROLE_GUEST  2

#define CHOICE_TWO  1
#define CHOICE_MON  2
#define CHOICE_ONE  3

#define FLAG_SPLIT  1
#define FLAG_REMATCH 2

struct PartyChunk
{
    u8 type;
    u8 idx;
    u8 tag;
    u8 seq;
    u8 mapGroup;
    u8 mapNum;
    u8 data[CHUNK_BYTES];
};

struct ExpMessage
{
    u8 type;
    u8 expLo;
    u8 expHi;
    u8 id;
    u8 mapGroup;
    u8 mapNum;
    u8 personality[4];
    u8 species[2];
};

// Sent by the host until the guest's game says it takes part. Two parts, as
// a message has room for six bytes of data.
//   part 0: seed (4), host team tag, guest team tag
//   part 1: trainer A (2), trainer B (2), flags (1: bit 0 = one trainer plays both)
struct StartMessage
{
    u8 type;
    u8 part;
    u8 pad;
    u8 session;
    u8 mapGroup;
    u8 mapNum;
    u8 data[6];
};

struct SyncMessage
{
    u8 type;
    u8 startAck;    // the guest takes part
    u8 ackN;        // how many choices of the other player have arrived, in order
    u8 session;
    u8 mapGroup;
    u8 mapNum;
    u8 data[6];
};

struct ChoiceMessage
{
    u8 type;
    u8 n;           // position in the sender's choices
    u8 pad;
    u8 session;
    u8 mapGroup;
    u8 mapNum;
    u8 data[6];     // RemoteChoice: kind, a, b, c, d
};

STATIC_ASSERT(sizeof(struct StartMessage) == 12, StartMessageIs12Bytes);
STATIC_ASSERT(sizeof(struct SyncMessage) == 12, SyncMessageIs12Bytes);
STATIC_ASSERT(sizeof(struct ChoiceMessage) == 12, ChoiceMessageIs12Bytes);
STATIC_ASSERT(sizeof(struct PartyChunk) == 12, PartyChunkIs12Bytes);
STATIC_ASSERT(sizeof(struct ExpMessage) == 12, ExpMessageIs12Bytes);

// The first three fields are exactly the wire payload, back to back, so the
// chunks are written straight into them (no separate assembly copy).
struct PeerTeam
{
    struct Pokemon mons[SEND_SIZE];
    u8 name[NAME_BYTES];
    u16 phrases[PHRASE_COUNT][PHRASE_WORDS];
    u8 got[(CHUNK_COUNT + 7) / 8];
    u8 gotCount;
    u8 asmTag;
    bool8 ready;
    u8 readyTag;
    u8 gender;
};

STATIC_ASSERT(offsetof(struct PeerTeam, name) == TEAM_BYTES, PeerNameFollowsMons);
STATIC_ASSERT(offsetof(struct PeerTeam, phrases) == TEAM_BYTES + NAME_BYTES, PeerPhrasesFollowName);
STATIC_ASSERT(offsetof(struct PeerTeam, got) >= PAYLOAD_BYTES, PeerPayloadFits);

struct PendingAward
{
    u32 personality;
    u16 species;
    u16 exp;
    u8 id;
    u8 sendsLeft;
    u8 cooldown;
};

struct SeenAward
{
    u32 personality;
    u8 id;
    bool8 used;
};

EWRAM_DATA bool8 gRemoteBattleActive = FALSE;
EWRAM_DATA bool8 gRemoteSplitTrainer = FALSE;
EWRAM_DATA bool8 gRemoteHumanBattle = FALSE;
EWRAM_DATA bool8 gRemoteVersus = FALSE;

static EWRAM_DATA struct PeerTeam sPeers[REMOTE_MAX_PLAYERS] = {0};

// A new team is put together here and only replaces the one in use when it is
// complete, so the other player never drops out ("not ready") while their
// team is being sent again. One at a time: a second player's new team waits.
static EWRAM_DATA struct PeerTeam sStage = {0};
static EWRAM_DATA u8 sStageSlot = 0;     // the slot being put together + 1, 0 = none
static EWRAM_DATA u16 sStageIdle = 0;
static EWRAM_DATA u16 sBurstLeft = 0;

// What the local player sends.
static EWRAM_DATA struct Pokemon sSendMons[SEND_SIZE] = {0};
static EWRAM_DATA u8 sSendName[NAME_BYTES] = {0};
static EWRAM_DATA u16 sSendPhrases[PHRASE_COUNT][PHRASE_WORDS] = {{0}};
static EWRAM_DATA u8 sSendTag = 0;
static EWRAM_DATA u32 sSendHash = 0;
static EWRAM_DATA u8 sSendPick[SEND_SIZE] = {0};
static EWRAM_DATA u8 sSendCount = 0;
static EWRAM_DATA bool8 sSendValid = FALSE;
static EWRAM_DATA u8 sSendCursor = 0;
static EWRAM_DATA u16 sFrame = 0;

static EWRAM_DATA struct PendingAward sAwards[AWARD_MAX] = {0};
static EWRAM_DATA struct SeenAward sSeen[SEEN_AWARDS] = {0};
static EWRAM_DATA u8 sSeenNext = 0;
static EWRAM_DATA u8 sNextAwardId = 1;

// State of the battle being set up or just fought.
static EWRAM_DATA bool8 sRematch = FALSE;
static EWRAM_DATA u8 sLockedSlot = REMOTE_MAX_PLAYERS;
// The amount itself, never the stored form: every battle starts with a new
// encryption key, and a copy made before it would no longer decode.
static EWRAM_DATA u32 sMoneyBefore = 0;
static EWRAM_DATA bool8 sWrapped = FALSE;
static EWRAM_DATA MainCallback sRealCallback = NULL;
static EWRAM_DATA u8 sPick[SEND_SIZE] = {0};
static EWRAM_DATA u8 sPickCount = 0;
static EWRAM_DATA u32 sExpBefore[TEAM_SIZE] = {0};
static EWRAM_DATA u8 sPartnerGender = MALE;
static EWRAM_DATA u8 sPartnerLook = 0;
static EWRAM_DATA struct Pokemon sVersusEnemy[SEND_SIZE] = {{0}};
static EWRAM_DATA u8 sPartnerName[NAME_BYTES + 1] = {0};
static EWRAM_DATA struct Pokemon sBattleParty[PARTY_SIZE] = {0};

// The human partner battle.
static EWRAM_DATA u8 sRole = ROLE_NONE;
static EWRAM_DATA u8 sSession = 0;
static EWRAM_DATA u8 sSessionCounter = 0;
static EWRAM_DATA u8 sPartnerSlot = 0;
static EWRAM_DATA u32 sSeed = 0;
static EWRAM_DATA bool8 sAwaitingAck = FALSE;
static EWRAM_DATA bool8 sStartAcked = FALSE;
static EWRAM_DATA u16 sStartWait = 0;
static EWRAM_DATA u8 sHostTag = 0;
static EWRAM_DATA u8 sGuestTag = 0;
static EWRAM_DATA u16 sTrainerA = 0;
static EWRAM_DATA u16 sTrainerB = 0;
static EWRAM_DATA u8 sStartFlags = 0;
static EWRAM_DATA u32 sSpeechA = 0;          // the trainers' defeat speeches (ROM addresses)
static EWRAM_DATA u32 sSpeechB = 0;
static EWRAM_DATA u16 sMergeOwnTrainer = 0;   // my own trainer, when two single trainers are joined
static EWRAM_DATA u32 sMergeOwnSpeech = 0;
static EWRAM_DATA u8 sStartParts = 0;        // bit 0 / bit 1: which parts arrived
static EWRAM_DATA u8 sStartSession = 0;
static EWRAM_DATA u8 sStartSlot = 0;
static EWRAM_DATA u16 sGuestPendingAge = 0;
static EWRAM_DATA u16 sGuestAcceptAge = 0;
static EWRAM_DATA bool8 sGuestAccepting = FALSE;
// A nearby player was asked to join a fight they did not start.
static EWRAM_DATA bool8 sInviteActive = FALSE;
static EWRAM_DATA bool8 sInviteAccepted = FALSE;
static EWRAM_DATA u16 sInviteAge = 0;
static EWRAM_DATA bool8 sDeclinePending = FALSE;
static EWRAM_DATA u8 sDeclineSession = 0;
static EWRAM_DATA bool8 sRemoteAI = FALSE;
static EWRAM_DATA u16 sWaitFrames = 0;
static EWRAM_DATA u16 sBattleFrame = 0;
static EWRAM_DATA u16 sLastHeardFrame = 0;      // last sync/choice from the other game
static EWRAM_DATA u16 sLastWaitFrame = 0;       // last frame this game waited for a choice
static EWRAM_DATA u16 sPeerWaitFrame = 0;       // last sync that said the other game waits
static EWRAM_DATA bool8 sPeerWaiting = FALSE;
static EWRAM_DATA bool8 sDriftSeen = FALSE;
static EWRAM_DATA u16 sDeadlockFrames = 0;
static EWRAM_DATA u8 sWaitMsgState = 0;         // 0 none, 1 waiting, 2 waiting + no signal
// A fingerprint of the battle at the start of each turn, kept for a few turns
// so it can be compared with the other game's.
#define HASH_TURNS 4
static EWRAM_DATA u8 sHashTurn[HASH_TURNS] = {0};
static EWRAM_DATA u16 sHashValue[HASH_TURNS] = {0};
static EWRAM_DATA bool8 sHashUsed[HASH_TURNS] = {0};
static EWRAM_DATA u8 sLastTurnSeen = 0xFF;
static EWRAM_DATA u8 sLatestHashTurn = 0;
static EWRAM_DATA bool8 sHaveHash = FALSE;
static EWRAM_DATA struct RemoteChoice sOut[CHOICE_RING] = {0};
static EWRAM_DATA u8 sOutNext = 0;           // number of the next choice to be made
static EWRAM_DATA u8 sOutAcked = 0;          // choices before this one have arrived
static EWRAM_DATA u8 sResendCursor = 0;
static EWRAM_DATA struct RemoteChoice sIn[CHOICE_RING] = {0};
static EWRAM_DATA u8 sInNext = 0;            // number of the next choice to arrive
static EWRAM_DATA u8 sInRead = 0;            // number of the next choice to use

// ---------------------------------------------------------------------------
// The local team
// ---------------------------------------------------------------------------

static bool8 IsUsable(struct Pokemon *mon)
{
    return GetMonData(mon, MON_DATA_SPECIES) != SPECIES_NONE
        && !GetMonData(mon, MON_DATA_IS_EGG)
        && GetMonData(mon, MON_DATA_HP) != 0;
}

// Picks the first usable Pokémon, up to max, in party order.
static u8 BuildTeamOf(u8 *pick, u8 max)
{
    u8 count = 0;
    u8 i;

    for (i = 0; i < PARTY_SIZE && count < max; i++)
    {
        if (IsUsable(&gPlayerParty[i]))
            pick[count++] = i;
    }
    return count;
}

static u8 BuildMyTeam(u8 *pick)
{
    return BuildTeamOf(pick, TEAM_SIZE);
}

static u8 SendByte(u16 offset)
{
    if (offset < TEAM_BYTES)
        return ((u8 *)sSendMons)[offset];
    if (offset < TEAM_BYTES + NAME_BYTES)
        return sSendName[offset - TEAM_BYTES];
    if (offset < PAYLOAD_BYTES)
    {
        u16 o = offset - TEAM_BYTES - NAME_BYTES;
        u16 word = sSendPhrases[o / (PHRASE_WORDS * 2)][(o / 2) % PHRASE_WORDS];

        return (o & 1) ? (word >> 8) : (word & 0xFF);
    }
    return 0;
}

// A key made only of what matters in a fight. Things that drift while
// walking (friendship, experience, egg steps) are left out, so the team that
// was sent stays the same, and so does its tag, until something real changes.
// A tag that moved every 30 s made the host's start message stale (the
// "Join?" question never appeared).
static u32 BattleKeyOfTeam(const u8 *pick, u8 count)
{
    u32 key = 2166136261u;
    u8 i, m;

    key = (key ^ count) * 16777619u;
    for (i = 0; i < count; i++)
    {
        struct Pokemon *mon = &gPlayerParty[pick[i]];

        key = (key ^ GetMonData(mon, MON_DATA_SPECIES)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_PERSONALITY)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_OT_ID)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_LEVEL)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_HP)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_MAX_HP)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_STATUS)) * 16777619u;
        key = (key ^ GetMonData(mon, MON_DATA_HELD_ITEM)) * 16777619u;
        for (m = 0; m < 4; m++)
        {
            key = (key ^ GetMonData(mon, MON_DATA_MOVE1 + m)) * 16777619u;
            key = (key ^ GetMonData(mon, MON_DATA_PP1 + m)) * 16777619u;
        }
    }
    for (i = 0; i < PLAYER_NAME_LENGTH; i++)
        key = (key ^ gSaveBlock2Ptr->playerName[i]) * 16777619u;
    for (i = 0; i < PHRASE_WORDS; i++)
    {
        key = (key ^ gSaveBlock1Ptr->easyChatBattleStart[i]) * 16777619u;
        key = (key ^ gSaveBlock1Ptr->easyChatBattleWon[i]) * 16777619u;
        key = (key ^ gSaveBlock1Ptr->easyChatBattleLost[i]) * 16777619u;
    }
    return key;
}

static EWRAM_DATA u32 sBattleKey = 0;

static void RefreshSendBuffer(void)
{
    u8 pick[SEND_SIZE];
    u8 count = BuildTeamOf(pick, SEND_SIZE);
    u16 i;
    u8 tag;
    u32 hash;
    u32 key = BattleKeyOfTeam(pick, count);

    if (gMain.inBattle)
        return;     // the team peers see stays as it was when the fight began
    if (sSendValid && count != 0 && key == sBattleKey)
        return;     // nothing that matters changed: keep the team and tag as sent
    sBattleKey = key;

    for (i = 0; i < SEND_SIZE; i++)
    {
        if (i < count)
            sSendMons[i] = gPlayerParty[pick[i]];
        else
            ZeroMonData(&sSendMons[i]);
    }
    for (i = 0; i < NAME_BYTES; i++)
        sSendName[i] = EOS;
    StringCopyN(sSendName, gSaveBlock2Ptr->playerName, PLAYER_NAME_LENGTH);
    for (i = 0; i < PHRASE_WORDS; i++)
    {
        sSendPhrases[0][i] = gSaveBlock1Ptr->easyChatBattleStart[i];
        sSendPhrases[1][i] = gSaveBlock1Ptr->easyChatBattleWon[i];
        sSendPhrases[2][i] = gSaveBlock1Ptr->easyChatBattleLost[i];
    }

    // The tag says "this is the same team as before". It has to change
    // whenever the team does, order included: a weak checksum let some
    // reorderings (swapping the 1st and 3rd, say) keep the same tag, so the
    // other game kept the old order and showed the wrong Pokemon.
    hash = 2166136261u;
    for (i = 0; i < PAYLOAD_BYTES; i++)
        hash = (hash ^ SendByte(i)) * 16777619u;
    tag = (hash ^ (hash >> 8) ^ (hash >> 16) ^ (hash >> 24)) & 0xFF;
    if (tag == 0)
        tag = 1;
    if (hash != sSendHash && tag == sSendTag)
        tag = (tag == 255) ? 1 : tag + 1;
    sSendHash = hash;

    for (i = 0; i < count; i++)
        sSendPick[i] = pick[i];
    sSendCount = count;
    sSendTag = tag;
    sSendValid = count != 0;
    // Start the new team from its first piece, and send it quickly for a while.
    sSendCursor = 0;
    sBurstLeft = CHUNK_COUNT * CHUNK_BURST_CYCLES;
}

// ---------------------------------------------------------------------------
// Sending
// ---------------------------------------------------------------------------

// Builds an event byte by byte (the message structs are byte-aligned) and
// queues it for the link. FALSE when the transmit ring is busy.
static bool8 PushMessage(u8 kind, u8 b1, u8 b2, u8 b3, const u8 *data)
{
    struct RemoteEvent event;
    u8 *bytes = (u8 *)&event;
    u8 i;

    bytes[0] = kind;
    bytes[1] = b1;
    bytes[2] = b2;
    bytes[3] = b3;
    bytes[4] = gSaveBlock1Ptr->location.mapGroup;
    bytes[5] = gSaveBlock1Ptr->location.mapNum;
    for (i = 0; i < 6; i++)
        bytes[6 + i] = data[i];
    if (kind != REMOTE_EVENT_BPARTY)
        return RemotePlayer_TryPushTxPriority(&event);
    return RemotePlayer_TryPushTx(&event);
}

static void SendNextChunk(void)
{
    u8 data[CHUNK_BYTES];
    u8 i;

    for (i = 0; i < CHUNK_BYTES; i++)
        data[i] = SendByte(sSendCursor * CHUNK_BYTES + i);
    if (!PushMessage(REMOTE_EVENT_BPARTY, sSendCursor, sSendTag, RemotePlayer_NextTxSeq(), data))
        return;
    if (sBurstLeft != 0)
        sBurstLeft--;
    sSendCursor++;
    if (sSendCursor >= CHUNK_COUNT)
        sSendCursor = 0;
}

static void SendPendingAwards(void)
{
    u8 i;

    for (i = 0; i < AWARD_MAX; i++)
    {
        struct PendingAward *award = &sAwards[i];
        u8 data[6];

        if (award->sendsLeft == 0)
            continue;
        if (award->cooldown != 0)
        {
            award->cooldown--;
            continue;
        }

        data[0] = award->personality & 0xFF;
        data[1] = (award->personality >> 8) & 0xFF;
        data[2] = (award->personality >> 16) & 0xFF;
        data[3] = award->personality >> 24;
        data[4] = award->species & 0xFF;
        data[5] = award->species >> 8;
        if (!PushMessage(REMOTE_EVENT_BEXP, award->exp & 0xFF, award->exp >> 8, award->id, data))
            return;
        award->sendsLeft--;
        award->cooldown = AWARD_PERIOD_FRAMES;
    }
}

static void QueueAward(struct Pokemon *mon, u32 before)
{
    u32 after = GetMonData(mon, MON_DATA_EXP);
    u32 gained;
    u8 i;

    if (after <= before)
        return;
    gained = after - before;
    if (gained > 0xFFFF)
        gained = 0xFFFF;

    for (i = 0; i < AWARD_MAX; i++)
    {
        if (sAwards[i].sendsLeft == 0)
        {
            sAwards[i].personality = GetMonData(mon, MON_DATA_PERSONALITY);
            sAwards[i].species = GetMonData(mon, MON_DATA_SPECIES);
            sAwards[i].exp = gained;
            sAwards[i].id = sNextAwardId++;
            if (sNextAwardId == 0)
                sNextAwardId = 1;
            sAwards[i].sendsLeft = AWARD_SENDS;
            sAwards[i].cooldown = 0;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Receiving
// ---------------------------------------------------------------------------

// "<name> joined!" banner: once per friend, when their team (and so their name)
// has fully arrived. Shown when the overworld is free to take it.
static EWRAM_DATA u8 sJoinSeen[REMOTE_MAX_PLAYERS] = {0};
static EWRAM_DATA u8 sJoinPending[REMOTE_MAX_PLAYERS] = {0};
static const u8 sText_JoinedSuffix[] = _(" joined!");
static const u8 sText_JoinedPlain[] = _("Player joined!");

void RemoteBattle_NotePlayerGone(u8 slot)
{
    if (slot < REMOTE_MAX_PLAYERS)
    {
        sJoinSeen[slot] = FALSE;
        sJoinPending[slot] = FALSE;
    }
}

static void TickJoinBanner(void)
{
    u8 i;
    u8 text[21];

    if (gMain.inBattle || gMain.callback2 != CB2_Overworld || ArePlayerFieldControlsLocked())
        return;
    for (i = 0; i < REMOTE_MAX_PLAYERS; i++)
    {
        if (!sJoinPending[i] || !RemotePlayer_SlotVisible(i))
            continue;
        sJoinPending[i] = FALSE;
        if (sPeers[i].name[0] != EOS)
        {
            StringCopyN(text, sPeers[i].name, NAME_BYTES);
            text[NAME_BYTES] = EOS;
            StringAppend(text, sText_JoinedSuffix);
        }
        else
        {
            StringCopy(text, sText_JoinedPlain);
        }
        ShowMapNamePopupText(text);
        return;     // one banner at a time; the next friend's comes on a later frame
    }
}

static void CompleteTeam(struct PeerTeam *peer)
{
    u8 i;

    peer->name[NAME_BYTES - 1] = EOS;

    // Anything that does not look like a Pokémon is dropped.
    for (i = 0; i < SEND_SIZE; i++)
    {
        struct Pokemon *mon = &peer->mons[i];

        if (GetMonData(mon, MON_DATA_SANITY_IS_BAD_EGG) || GetMonData(mon, MON_DATA_IS_EGG)
         || GetMonData(mon, MON_DATA_SPECIES) == SPECIES_NONE
         || GetMonData(mon, MON_DATA_SPECIES) >= NUM_SPECIES)
            ZeroMonData(mon);
    }
    peer->readyTag = peer->asmTag;
    peer->ready = GetMonData(&peer->mons[0], MON_DATA_SPECIES) != SPECIES_NONE;
}

static void HandlePartyChunk(u8 slot, const struct PartyChunk *chunk)
{
    struct PeerTeam *peer = &sPeers[slot];
    u8 *dest = (u8 *)&sStage;
    u8 i;

    if (chunk->idx >= CHUNK_COUNT || chunk->tag == 0)
        return;
    // Never touch a team that is in use, or one that is already complete.
    // While this game waits for the other player to answer its start, the
    // other player's (changed) team may still be arriving: the fight is built
    // from a copy, so taking the new one in is safe (TickHostStart refreshes).
    if (gMain.inBattle || (gRemoteBattleActive && !sAwaitingAck))
        return;
    if (peer->ready && chunk->tag == peer->readyTag)
        return;
    if (sStageSlot != slot + 1 || chunk->tag != sStage.asmTag)
    {
        // Another player's team is being put together: wait for it.
        if (sStageSlot != 0 && sStageSlot != slot + 1)
            return;
        // The sender's team changed: start over (the old team stays in use).
        sStageSlot = slot + 1;
        sStage.asmTag = chunk->tag;
        sStage.gotCount = 0;
        for (i = 0; i < sizeof(sStage.got); i++)
            sStage.got[i] = 0;
    }
    sStageIdle = 0;
    if (sStage.got[chunk->idx >> 3] & (1 << (chunk->idx & 7)))
        return;
    for (i = 0; i < CHUNK_BYTES; i++)
    {
        u16 o = chunk->idx * CHUNK_BYTES + i;

        if (o < PAYLOAD_BYTES)
            dest[o] = chunk->data[i];
    }
    sStage.got[chunk->idx >> 3] |= 1 << (chunk->idx & 7);
    sStage.gotCount++;
    if (sStage.gotCount == CHUNK_COUNT)
    {
        CompleteTeam(&sStage);
        memcpy(peer, &sStage, PAYLOAD_BYTES);
        peer->asmTag = sStage.asmTag;
        peer->readyTag = sStage.readyTag;
        peer->ready = sStage.ready;
        sStageSlot = 0;
        if (peer->ready && !sJoinSeen[slot])
        {
            sJoinSeen[slot] = TRUE;
            sJoinPending[slot] = TRUE;
        }
    }
}

static void ApplyAward(u32 personality, u16 species, u16 exp)
{
    u8 i;

    for (i = 0; i < PARTY_SIZE; i++)
    {
        struct Pokemon *mon = &gPlayerParty[i];
        u32 current;
        u32 cap;
        u32 total;
        u8 level;
        u8 newLevel;

        if (GetMonData(mon, MON_DATA_SPECIES) != species || GetMonData(mon, MON_DATA_PERSONALITY) != personality)
            continue;
        level = GetMonData(mon, MON_DATA_LEVEL);
        if (level >= MAX_LEVEL)
            return;

        current = GetMonData(mon, MON_DATA_EXP);
        cap = gExperienceTables[gSpeciesInfo[species].growthRate][MAX_LEVEL];
        total = current + exp;
        if (total > cap)
            total = cap;
        SetMonData(mon, MON_DATA_EXP, &total);

        newLevel = GetLevelFromMonExp(mon);
        if (newLevel != level)
        {
            // Stats follow the level; the game keeps the current HP in step
            // when the maximum changes. Evolution and new moves wait for the
            // player to level up the usual way.
            SetMonData(mon, MON_DATA_LEVEL, &newLevel);
            CalculateMonStats(mon);
        }
        return;
    }
}

static void HandleExpMessage(const struct ExpMessage *msg)
{
    u32 personality = msg->personality[0] | (msg->personality[1] << 8)
                    | (msg->personality[2] << 16) | ((u32)msg->personality[3] << 24);
    u16 species = msg->species[0] | (msg->species[1] << 8);
    u16 exp = msg->expLo | (msg->expHi << 8);
    u8 i;

    if (exp == 0 || species == SPECIES_NONE || species >= NUM_SPECIES)
        return;
    // The same award arrives several times; apply each once.
    for (i = 0; i < SEEN_AWARDS; i++)
    {
        if (sSeen[i].used && sSeen[i].id == msg->id && sSeen[i].personality == personality)
            return;
    }
    sSeen[sSeenNext].used = TRUE;
    sSeen[sSeenNext].id = msg->id;
    sSeen[sSeenNext].personality = personality;
    sSeenNext = (sSeenNext + 1) % SEEN_AWARDS;

    ApplyAward(personality, species, exp);
}

static EWRAM_DATA u8 sLastSession = 0;
static EWRAM_DATA u8 sLastSessionSlot = 0xFF;    // who ran it: every game counts its fights from 1

// Both players talked to the same trainer: each game starts as the host and
// asks the other to join. The game with the lower seed stays host; the other
// gives up its own start and takes part as the guest, inside the script it
// is already running, so the trainer's dialogue and flags play out as usual.
static EWRAM_DATA bool8 sYielded = FALSE;
static EWRAM_DATA u32 sFlagsBefore = 0;
static EWRAM_DATA u16 sTrainerBBefore = 0;
static EWRAM_DATA bool8 sStartTimedOut = FALSE;
static EWRAM_DATA bool8 sWaitShown = FALSE;
static EWRAM_DATA bool8 sAwaitingNear = FALSE;
static EWRAM_DATA bool8 sNearGaveUp = FALSE;
static EWRAM_DATA u16 sNearWait = 0;

static const u8 sText_WaitingForPlayer[] = _("Waiting for the other player...");
static const u8 sText_WaitingNear[] = _("Waiting for the other player\nto come closer...");
static const u8 sText_NoReply[] = _("The other player did not join.\nStarting the battle alone.");
static const u8 sText_IntroIsFighting[] = _(" is fighting\n");
static const u8 sText_IntroSpace[] = _(" ");
static const u8 sText_IntroJoined[] = _("!\pYou joined in!");
static const u8 sText_InviteTail[] = _(" is fighting!\nJoin?  A: Yes   B: No");

// The message box of the field, as the link rooms use while they wait.
void RemoteBattle_ShowWaiting(u8 which)
{
    if (!sWaitShown)
    {
        LoadMessageBoxAndBorderGfx();
        DrawDialogueFrame(0, FALSE);
        sWaitShown = TRUE;
    }
    FillWindowPixelBuffer(0, PIXEL_FILL(1));
    AddTextPrinterParameterized(0, FONT_NORMAL, which == 3 ? gStringVar4 : (which == 2 ? sText_WaitingNear : (which == 1 ? sText_NoReply : sText_WaitingForPlayer)), 0, 1, 0, NULL);
    CopyWindowToVram(0, COPYWIN_FULL);
}

void RemoteBattle_HideWaiting(void)
{
    if (!sWaitShown)
        return;
    sWaitShown = FALSE;
    ClearDialogWindowAndFrame(0, TRUE);
}

bool8 RemoteBattle_AwaitingNear(void)
{
    return sAwaitingNear;
}

bool8 RemoteBattle_StartTimedOut(void)
{
    return sStartTimedOut;
}
static EWRAM_DATA u8 sCompSession = 0;
static EWRAM_DATA u8 sCompParts = 0;
static EWRAM_DATA u32 sCompSeed = 0;
static EWRAM_DATA u8 sCompHostTag = 0;
static EWRAM_DATA u8 sCompGuestTag = 0;
static EWRAM_DATA u16 sCompTrainerA = 0;
static EWRAM_DATA u16 sCompTrainerB = 0;
static EWRAM_DATA u8 sCompFlags = 0;
static EWRAM_DATA u8 sCompAge = 0;
static EWRAM_DATA u32 sCompSpeechA = 0;
static EWRAM_DATA u32 sCompSpeechB = 0;

bool8 RemoteBattle_Yielded(void)
{
    return sYielded;
}

// Takes back what the host set up for a fight together.
static void UndoHostSetup(void)
{
    LoadPlayerParty();
    CalculatePlayerPartyCount();
    sAwaitingAck = FALSE;
    gRemoteBattleActive = FALSE;
    gRemoteHumanBattle = FALSE;
    gRemoteSplitTrainer = FALSE;
    sRole = ROLE_NONE;
    gBattleTypeFlags = sFlagsBefore;
    gTrainerBattleOpponent_B = sTrainerBBefore;
}

static u32 UnpackRomAddress(const u8 *b);

static EWRAM_DATA u16 sKeepSince = 0;
static EWRAM_DATA u8 sCompDiagSession = 0;
static EWRAM_DATA u8 sCompDecisionLogged = 0;

static void HandleCompetingStart(u8 slot, const struct StartMessage *msg)
{
    if (msg->session == 0 || slot != sPartnerSlot)
        return;
    if (msg->session != sCompSession)
    {
        sCompSession = msg->session;
        sCompParts = 0;
    }
    if (msg->part == 3)
    {
        // What the other game's trainers say when they lose.
        sCompSpeechA = UnpackRomAddress(msg->data);
        sCompSpeechB = UnpackRomAddress(msg->data + 3);
        return;
    }
    if (msg->part == 0)
    {
        sCompSeed = msg->data[0] | (msg->data[1] << 8) | (msg->data[2] << 16) | ((u32)msg->data[3] << 24);
        sCompHostTag = msg->data[4];
        sCompGuestTag = msg->data[5];
        sCompParts |= 1;
    }
    else if (msg->part == 1)
    {
        sCompTrainerA = msg->data[0] | (msg->data[1] << 8);
        sCompTrainerB = msg->data[2] | (msg->data[3] << 8);
        sCompFlags = msg->data[4];
        sCompAge = msg->data[5];
        sCompParts |= 2;
    }
    if (sCompParts != 3)
        return;

    // Both players challenged at the same time (the same trainer or two
    // different ones): the teams must match what each side chose, and the one
    // with the lower seed hosts. The other joins that fight at once.
    if (sCompGuestTag != sSendTag || sCompHostTag != sGuestTag || !sSendValid)
    {
        // The two games disagree about somebody's team: nothing is decided and
        // both fights go ahead alone. Say so, once per start.
        if (sCompDiagSession != sCompSession)
        {
            u8 d[6] = {0};

            sCompDiagSession = sCompSession;
            d[0] = sSendTag;
            d[1] = sGuestTag;
            d[2] = sCompHostTag;
            d[3] = sCompGuestTag;
            d[4] = sSendValid;
            RemoteSocial_SendDebug(0xF8, 2, d);     // competing start: team tags do not match
        }
        return;
    }
    // Whoever has been waiting longer keeps the fight: talking to a trainer
    // that somebody else is already fighting, while they wait for a partner,
    // joins that fight. Within the same moment the lower seed hosts.
    {
        u8 myAge = sStartWait >> 5;
        // Two different single trainers, one talked to by each player: the
        // fight becomes one with both of them, the host's trainer first.
        bool8 twoTrainers = (sCompFlags & FLAG_SPLIT) && (sStartFlags & FLAG_SPLIT)
                         && gRemoteSplitTrainer && sCompTrainerA != sTrainerA;
        bool8 keep = sCompAge < myAge || (sCompAge == myAge && sCompSeed < sSeed);

        // Both games can each find that the other waited less (the ages they
        // hold are a moment old) and both keep: then neither ever joins. If
        // that goes on for 1.5 s, only the seeds decide.
        if (keep)
        {
            if (sKeepSince == 0)
                sKeepSince = sFrame | 1;
            else if ((u16)(sFrame - sKeepSince) > 90)
                keep = sCompSeed < sSeed;
        }
        {
            u8 d[6] = {0};

            d[0] = myAge;
            d[1] = sCompAge;
            d[2] = keep;
            d[3] = sSeed & 0xFF;
            d[4] = sCompSeed & 0xFF;
            if (sCompDecisionLogged != keep + 1)
            {
                sCompDecisionLogged = keep + 1;
                RemoteSocial_SendDebug(0xF8, keep, d);  // competing start: 1 keep hosting, 0 join
            }
        }

        if (keep)
        {
            if (twoTrainers)
            {
                sTrainerB = sCompTrainerA;
                gTrainerBattleOpponent_B = sCompTrainerA;
                gRemoteSplitTrainer = FALSE;
                sStartFlags &= ~FLAG_SPLIT;
                BattleSetup_SetDefeatSpeech((u8 *)BattleSetup_GetDefeatSpeech(FALSE), (u8 *)sCompSpeechA);
            }
            return;
        }
        if (twoTrainers)
            sMergeOwnTrainer = sTrainerA;
        else
            sMergeOwnTrainer = 0;
        sMergeOwnSpeech = (u32)BattleSetup_GetDefeatSpeech(FALSE);
    }

    // Undo the host's setup and become the guest of the other game's battle.
    UndoHostSetup();
    sYielded = TRUE;

    sSeed = sCompSeed;
    sTrainerA = sCompTrainerA;
    sTrainerB = sCompTrainerB;
    sSpeechA = sCompSpeechA;
    sSpeechB = sCompSpeechB;
    sHostTag = sCompHostTag;
    sGuestTag = sCompGuestTag;
    sStartFlags = sCompFlags;
    if (sMergeOwnTrainer != 0)
    {
        // The other player's trainer is the first, mine is the second.
        sTrainerB = sMergeOwnTrainer;
        sSpeechB = sMergeOwnSpeech;
        sStartFlags &= ~FLAG_SPLIT;
    }
    sStartSession = sCompSession;
    sStartSlot = slot;
    sGuestPendingAge = 0;
    sStartParts = 3;
    sCompParts = 0;
}

// A ROM address in three bytes (0 = none, or not in the ROM).
// The speeches are sent as an offset from a fixed script label, not as an
// absolute ROM address: two builds of the ROM (e.g. a cart with a smaller save
// layout) have the same data in different places, but the same distance apart.
extern const u8 *gStdScripts[];
#define ROM_ADDR_BIAS 0x800000

static u32 UnpackRomAddress(const u8 *b)
{
    u32 low = b[0] | (b[1] << 8) | (b[2] << 16);
    u32 address;

    if (low == 0)
        return 0;
    address = (u32)gStdScripts + low - ROM_ADDR_BIAS;
    return (address >> 24) == 8 ? address : 0;
}

static void PackRomAddress(const u8 *text, u8 *b)
{
    u32 address = (u32)text;
    u32 low = 0;

    if (text != NULL && (address >> 24) == 8)
    {
        low = address - (u32)gStdScripts + ROM_ADDR_BIAS;
        if (low > 0xFFFFFF)
            low = 0;
    }
    b[0] = low & 0xFF;
    b[1] = (low >> 8) & 0xFF;
    b[2] = (low >> 16) & 0xFF;
}

static void HandleStartMessage(u8 slot, const struct StartMessage *msg)
{
    if (msg->part == 2)
    {
        // The invited player said no: the fight goes ahead alone.
        if (sRole == ROLE_HOST && sAwaitingAck && !sStartAcked && gRemoteHumanBattle
         && slot == sPartnerSlot && msg->session == sSession)
        {
            sStartTimedOut = TRUE;
            UndoHostSetup();
        }
        return;
    }
    if (sRole == ROLE_HOST && sAwaitingAck && !sStartAcked && gRemoteHumanBattle)
    {
        HandleCompetingStart(slot, msg);
        return;
    }
    if (sRole != ROLE_NONE || gMain.inBattle || gRemoteBattleActive)
        return;
    if (msg->session == 0 || (msg->session == sLastSession && slot == sLastSessionSlot))
        return;
    if (msg->session != sStartSession || slot != sStartSlot)
    {
        sStartSession = msg->session;
        sStartParts = 0;
        sSpeechA = 0;
        sSpeechB = 0;
        sStartSlot = slot;
        sGuestPendingAge = 0;
    }
    if (msg->part == 0)
    {
        sSeed = msg->data[0] | (msg->data[1] << 8) | (msg->data[2] << 16) | ((u32)msg->data[3] << 24);
        sHostTag = msg->data[4];
        sGuestTag = msg->data[5];
        sStartParts |= 1;
    }
    else if (msg->part == 1)
    {
        sTrainerA = msg->data[0] | (msg->data[1] << 8);
        sTrainerB = msg->data[2] | (msg->data[3] << 8);
        sStartFlags = msg->data[4];
        sStartParts |= 2;
    }
    else if (msg->part == 3)
    {
        // What the trainers say when they lose (their text is in the ROM both
        // games share, so a 24-bit address is enough). Not needed to start.
        sSpeechA = UnpackRomAddress(msg->data);
        sSpeechB = UnpackRomAddress(msg->data + 3);
    }
}

static void HandleSyncMessage(const struct SyncMessage *msg)
{
    if (sRole == ROLE_NONE || msg->session != sSession)
        return;
    sLastHeardFrame = sBattleFrame;
    sPeerWaiting = msg->data[4] != 0;
    if (sPeerWaiting)
        sPeerWaitFrame = sBattleFrame;
    if (msg->data[5] && gRemoteHumanBattle && !sRemoteAI)
        sRemoteAI = TRUE;
    if (sRole == ROLE_HOST && msg->startAck)
        sStartAcked = TRUE;
    // Only an acknowledgement for choices that were really sent counts.
    if ((u8)(msg->ackN - sOutAcked) <= (u8)(sOutNext - sOutAcked))
        sOutAcked = msg->ackN;

    // Both games must see the same battle at the start of every turn. If they
    // do not, they have drifted apart: stop trusting the other game's choices.
    if (msg->data[3] && gRemoteHumanBattle && !sRemoteAI)
    {
        u8 turn = msg->data[0];
        u8 slot = turn % HASH_TURNS;

        // The games may have drifted apart; the other player's choices are
        // still waited for (the AI only takes over after two minutes without
        // any contact), so a difference alone changes nothing.
        if (sHashUsed[slot] && sHashTurn[slot] == turn
         && sHashValue[slot] != (msg->data[1] | (msg->data[2] << 8)))
        {
            sDriftSeen = TRUE;
        }
    }
}

static void HandleChoiceMessage(const struct ChoiceMessage *msg)
{
    struct RemoteChoice *choice;

    if (sRole == ROLE_NONE || msg->session != sSession)
        return;
    sLastHeardFrame = sBattleFrame;
    // Choices arrive in order; anything else is a repeat or has to wait.
    if (msg->n != sInNext || (u8)(sInNext - sInRead) >= CHOICE_RING)
        return;
    choice = &sIn[sInNext & (CHOICE_RING - 1)];
    choice->kind = msg->data[0];
    choice->a = msg->data[1];
    choice->b = msg->data[2];
    choice->c = msg->data[3];
    choice->d = msg->data[4];
    sInNext++;
}

void RemoteBattle_HandleRx(const struct RemoteEvent *event)
{
    u8 slot = REMOTE_EVENT_SLOT(event->type);
    u8 kind = REMOTE_EVENT_KIND(event->type);

    if (slot >= REMOTE_MAX_PLAYERS)
        return;
    if (kind == REMOTE_EVENT_BPARTY)
        HandlePartyChunk(slot, (const struct PartyChunk *)event);
    else if (kind == REMOTE_EVENT_BEXP)
        HandleExpMessage((const struct ExpMessage *)event);
    else if (kind == REMOTE_EVENT_BSTART)
        HandleStartMessage(slot, (const struct StartMessage *)event);
    else if (kind == REMOTE_EVENT_BSYNC)
        HandleSyncMessage((const struct SyncMessage *)event);
    else if (kind == REMOTE_EVENT_BCHOICE)
        HandleChoiceMessage((const struct ChoiceMessage *)event);
    else if (kind == REMOTE_EVENT_SOCIAL)
        RemoteSocial_HandleRx(slot, event);
}

// ---------------------------------------------------------------------------
// The human partner: messages that go out
// ---------------------------------------------------------------------------

static void ResetChoiceRings(void)
{
    u8 i;

    sOutNext = 0;
    sOutAcked = 0;
    sResendCursor = 0;
    sInNext = 0;
    sInRead = 0;
    sWaitFrames = 0;
    sRemoteAI = FALSE;
    sLastHeardFrame = sBattleFrame;
    sLastWaitFrame = sBattleFrame - 100;
    sPeerWaitFrame = sBattleFrame - 100;
    sPeerWaiting = FALSE;
    sDeadlockFrames = 0;
    sWaitMsgState = 0;
    sLastTurnSeen = 0xFF;
    sHaveHash = FALSE;
    for (i = 0; i < HASH_TURNS; i++)
        sHashUsed[i] = FALSE;
    // What the last fight left behind must not be read as this fight's
    // first turn (the two games would hash different leftovers and each
    // would hand the other's side to the AI at once).
    memset(gBattleMons, 0, sizeof(gBattleMons));
    gBattlersCount = 0;
}

static void SendSync(void)
{
    u8 data[6];
    u8 i;

    for (i = 0; i < 6; i++)
        data[i] = 0;
    if (sHaveHash)
    {
        data[0] = sLatestHashTurn;
        data[1] = sHashValue[sLatestHashTurn % HASH_TURNS] & 0xFF;
        data[2] = sHashValue[sLatestHashTurn % HASH_TURNS] >> 8;
        data[3] = 1;
    }
    // "I am waiting for your choice" (this game waited within the last frames)
    data[4] = (u16)(sBattleFrame - sLastWaitFrame) <= 3;
    // "I have stopped trusting your choices": the other game must not keep
    // waiting for choices that will never come.
    data[5] = sRemoteAI;
    PushMessage(REMOTE_EVENT_BSYNC, sRole == ROLE_GUEST, sInNext, sSession, data);
}

static void SendChoice(u8 n)
{
    struct RemoteChoice *choice = &sOut[n & (CHOICE_RING - 1)];
    u8 data[6];

    data[0] = choice->kind;
    data[1] = choice->a;
    data[2] = choice->b;
    data[3] = choice->c;
    data[4] = choice->d;
    data[5] = 0;
    PushMessage(REMOTE_EVENT_BCHOICE, n, 0, sSession, data);
}

static EWRAM_DATA u8 sStartSentParts = 0;

static void SendStart(void)
{
    u8 data[6];

    data[0] = sSeed & 0xFF;
    data[1] = (sSeed >> 8) & 0xFF;
    data[2] = (sSeed >> 16) & 0xFF;
    data[3] = sSeed >> 24;
    data[4] = sHostTag;
    data[5] = sGuestTag;
    if (!(sStartSentParts & 1) && PushMessage(REMOTE_EVENT_BSTART, 0, 0, sSession, data))
        sStartSentParts |= 1;

    data[0] = sTrainerA & 0xFF;
    data[1] = sTrainerA >> 8;
    data[2] = sTrainerB & 0xFF;
    data[3] = sTrainerB >> 8;
    data[4] = sStartFlags;
    data[5] = sStartWait >> 5;     // how long this host has waited (about half-seconds)
    if (!(sStartSentParts & 2) && PushMessage(REMOTE_EVENT_BSTART, 1, 0, sSession, data))
        sStartSentParts |= 2;

    PackRomAddress(BattleSetup_GetDefeatSpeech(FALSE), data);
    PackRomAddress(BattleSetup_GetDefeatSpeech(TRUE), data + 3);
    if (!(sStartSentParts & 4) && PushMessage(REMOTE_EVENT_BSTART, 3, 0, sSession, data))
        sStartSentParts |= 4;
}

static void QueueOutgoing(u8 kind, u8 a, u8 b, u8 c, u8 d)
{
    struct RemoteChoice *choice;

    if ((u8)(sOutNext - sOutAcked) >= CHOICE_RING)
        return;     // the other game is far behind; it will give up first
    choice = &sOut[sOutNext & (CHOICE_RING - 1)];
    choice->kind = kind;
    choice->a = a;
    choice->b = b;
    choice->c = c;
    choice->d = d;
    SendChoice(sOutNext);
    sOutNext++;
}

// ---------------------------------------------------------------------------
// Choices made in the battle menu
// ---------------------------------------------------------------------------

// Versus: each game plays its own player as battler 0 against the other's
// team on battler 1, so the one who asked and the one who was asked see the
// same kind of battle. The guest's engine is the mirror image of the host's.
static bool8 IsLocalBattler(u8 battler)
{
    if (gRemoteVersus)
        return !(battler & 1);      // doubles: 0 and 2 are mine, 1 and 3 theirs
    return battler == (sRole == ROLE_GUEST ? 2 : 0);
}

static bool8 IsRemoteBattler(u8 battler)
{
    if (gRemoteVersus)
        return battler & 1;
    return battler == (sRole == ROLE_GUEST ? 0 : 2);
}

bool8 RemoteBattle_IsGuest(void)
{
    return gRemoteHumanBattle && !gRemoteVersus && sRole == ROLE_GUEST;
}

static EWRAM_DATA bool8 sSpectateMirror = FALSE;

static bool8 IsMirrored(void)
{
    return (gRemoteVersus && sRole == ROLE_GUEST) || sSpectateMirror;
}

// For spectators: the watched player's game was the mirror image.
void RemoteBattle_SetSpectateMirror(bool8 mirrored)
{
    sSpectateMirror = mirrored;
}

static EWRAM_DATA u16 sSpecPhrases[2][PHRASE_WORDS] = {{0}};   // the opponent's "won" and "lost"

u16 RemoteBattle_GetOppPhraseWord(u8 which, u8 idx)
{
    if (sPartnerSlot >= REMOTE_MAX_PLAYERS || !sPeers[sPartnerSlot].ready || which > 1 || idx >= PHRASE_WORDS)
        return 0;
    return sPeers[sPartnerSlot].phrases[which + 1][idx];
}

static EWRAM_DATA u16 sSpecOwnPhrases[2][PHRASE_WORDS] = {{0}};   // the watched player's own "won" and "lost"

u16 RemoteBattle_GetOwnPhraseWord(u8 which, u8 idx)
{
    if (which > 1 || idx >= PHRASE_WORDS)
        return 0;
    return sSendPhrases[which + 1][idx];
}

void RemoteBattle_SetSpectateOwnPhrase(u8 which, u8 idx, u16 word)
{
    if (which < 2 && idx < PHRASE_WORDS)
        sSpecOwnPhrases[which][idx] = word;
}

// After a trainer's speech in gStringVar4: the watched player's own phrase
// (0 won, 1 lost) on the next page.
void RemoteBattle_AppendWatchedPhrase(u8 which)
{
    u8 first[160];
    u8 second[128];
    u8 *end;

    StringCopyN(first, gStringVar4, sizeof(first) - 1);
    first[sizeof(first) - 1] = EOS;
    FrontierSpeechToString(sSpecOwnPhrases[which]);
    StringCopyN(second, gStringVar4, sizeof(second) - 1);
    second[sizeof(second) - 1] = EOS;
    StringCopy(gStringVar4, first);
    if (second[0] == EOS)
        return;
    end = gStringVar4 + StringLength(gStringVar4);
    *end++ = CHAR_PROMPT_CLEAR;
    StringCopy(end, second);
}

void RemoteBattle_SetSpectatePhrase(u8 which, u8 idx, u16 word)
{
    if (which < 2 && idx < PHRASE_WORDS)
        sSpecPhrases[which][idx] = word;
}

void RemoteBattle_SetSpectatePartner(const u8 *name, u8 gender, u8 look)
{
    u8 i;

    for (i = 0; i < NAME_BYTES && name[i] != EOS; i++)
        sPartnerName[i] = name[i];
    sPartnerName[i] = EOS;
    sPartnerGender = gender;
    sPartnerLook = look;
}

// A fight with a human partner: who stands on which side. The one who
// asked is battler 0, the one who was asked is battler 2.
bool8 RemoteBattle_IsCoopFight(void)
{
    return gRemoteHumanBattle && gRemoteBattleActive && !gRemoteVersus && sRole != ROLE_NONE;
}

void RemoteBattle_GetCoopSides(const u8 *names[2], u8 genders[2], u8 looks[2])
{
    u8 me = sRole == ROLE_GUEST ? 1 : 0;
    u8 other = me ^ 1;

    names[me] = gSaveBlock2Ptr->playerName;
    genders[me] = gSaveBlock2Ptr->playerGender;
    looks[me] = PlayerLook_Pack();
    names[other] = sPartnerName;
    genders[other] = sPartnerGender;
    looks[other] = sPartnerLook;
}

u8 RemoteBattle_GetPartnerGender(void)
{
    return sPartnerGender;
}

u32 RemoteBattle_GetSeed(void)
{
    return sSeed;
}

bool8 RemoteBattle_IsMirroredVersus(void)
{
    return gRemoteVersus && sRole == ROLE_GUEST;
}

// A speed tie is settled by a coin toss. In the mirrored engine the two
// battlers swap places, so the toss is turned around to pick the same
// Pokémon in both games.
bool8 RemoteBattle_TieRoll(void)
{
    u16 roll = Random() & 1;

    if (IsMirrored())
        roll ^= 1;
    return roll;
}

bool8 RemoteBattle_ControlsBattler(u8 battler)
{
    return gRemoteHumanBattle && !sRemoteAI && IsRemoteBattler(battler);
}

// Nothing is blocked any more: the guest's party menu is laid out from the
// guest's own flank, and item effects are relayed (see below).
bool8 RemoteBattle_BlockAction(u8 cursor)
{
    // The other player's bag cannot be replayed on the opponent's side.
    return gRemoteVersus && cursor == 1;
}

// An item used from the bag changes the user's party in the menu itself. The
// other game never sees that menu, so what the item did is sent along with
// the item and applied there too (the bag count stays with the user).
static EWRAM_DATA u8 sItemParty = 0;    // party id + 1, 0 when nothing was applied
static EWRAM_DATA u8 sItemMove = 0;

void RemoteBattle_ClearItemEffect(void)
{
    sItemParty = 0;
    sItemMove = 0;
}

void RemoteBattle_NoteItemEffect(u8 partyId, u8 moveIndex)
{
    if (!gRemoteHumanBattle || !gMain.inBattle)
        return;
    sItemParty = partyId + 1;
    sItemMove = moveIndex;
}

void RemoteBattle_ApplyItemEffect(u8 battler, u16 item, u8 partyPlus1, u8 moveIndex)
{
    u8 savedActive = gActiveBattler;
    u8 savedMenu = gBattlerInMenuId;

    if (partyPlus1 == 0 || partyPlus1 > PARTY_SIZE)
        return;
    gBattlerInMenuId = battler;
    PokemonUseItemEffects(&gPlayerParty[partyPlus1 - 1], item, partyPlus1 - 1, moveIndex, FALSE);
    gActiveBattler = savedActive;
    gBattlerInMenuId = savedMenu;
}

void RemoteBattle_CaptureTwoReturn(u8 battler, u8 ret8, u16 ret16)
{
    if (!gRemoteHumanBattle || sRemoteAI || !IsLocalBattler(battler))
        return;
    switch (ret8)
    {
    case B_ACTION_USE_MOVE:
    case B_ACTION_USE_ITEM:
    case B_ACTION_SWITCH:
    case B_ACTION_RUN:
    case B_ACTION_CANCEL_PARTNER:
    case B_ACTION_EXEC_SCRIPT:
        QueueOutgoing(CHOICE_TWO, ret8, ret16 & 0xFF, ret16 >> 8, 0);
        break;
    }
}

void RemoteBattle_CaptureChosenMon(u8 battler, u8 partyId, const u8 *order)
{
    if (!gRemoteHumanBattle || sRemoteAI || !IsLocalBattler(battler))
        return;
    if (order != NULL)
        QueueOutgoing(CHOICE_MON, partyId, order[0], order[1], order[2]);
    else
        QueueOutgoing(CHOICE_MON, partyId, 0, 1, 2);
}

void RemoteBattle_CaptureOne(u8 battler, u16 ret)
{
    if (!gRemoteHumanBattle || sRemoteAI || !IsLocalBattler(battler))
        return;
    if (ret == 0)
        RemoteBattle_ClearItemEffect();
    QueueOutgoing(CHOICE_ONE, ret & 0xFF, ret >> 8, sItemParty, sItemMove);
    RemoteBattle_ClearItemEffect();
}

#define BATTLE_WAIT_SHOW_FRAMES 30   // very short waits stay unannounced

static EWRAM_DATA bool8 sBattleWaitShown = FALSE;

static const u8 sText_WaitingNoSignal[] = _("Waiting for the other player...\nNo signal yet.");

static void HideBattleWait(void)
{
    if (!sBattleWaitShown)
        return;
    sBattleWaitShown = FALSE;
    sWaitMsgState = 0;
    BattlePutTextOnWindow(gText_EmptyString3, B_WIN_MSG);
}

// A spectator whose replay has caught up with the fight: say so, and clear
// the message when the next choice arrives.
void RemoteBattle_SpectatorWaiting(bool8 waiting)
{
    if (!waiting)
    {
        HideBattleWait();
        return;
    }
    if (!sBattleWaitShown)
    {
        BattlePutTextOnWindow(sText_WaitingForPlayer, B_WIN_MSG);
        sBattleWaitShown = TRUE;
        sWaitMsgState = 1;
    }
}

bool8 RemoteBattle_PopChoice(struct RemoteChoice *choice)
{
    if (sInRead == sInNext)
        return FALSE;
    *choice = sIn[sInRead & (CHOICE_RING - 1)];
    sInRead++;
    sWaitFrames = 0;
    sDeadlockFrames = 0;
    HideBattleWait();
    return TRUE;
}

// Called every frame while this game waits for the other player's choice.
// TRUE when the other game can no longer be reached (or both wait for each
// other for good): from then on the game plays that battler itself.
bool8 RemoteBattle_WaitTimedOut(void)
{
    bool8 quiet = (u16)(sBattleFrame - sLastHeardFrame) >= LINK_QUIET_FRAMES;
    bool8 peerWaits = sPeerWaiting && (u16)(sBattleFrame - sPeerWaitFrame) <= 60;

    sLastWaitFrame = sBattleFrame;
    if (sRemoteAI)
    {
        // This game (or the other) gave up on the link: play the battler.
        HideBattleWait();
        return TRUE;
    }
    if (sWaitFrames < 0xFFFF)
        ++sWaitFrames;

    // The message goes up quickly and says when no news arrives at all.
    if (sWaitFrames >= BATTLE_WAIT_SHOW_FRAMES)
    {
        u8 want = quiet ? 2 : 1;

        if (!sBattleWaitShown || sWaitMsgState != want)
        {
            BattlePutTextOnWindow(want == 2 ? sText_WaitingNoSignal : sText_WaitingForPlayer, B_WIN_MSG);
            sBattleWaitShown = TRUE;
            sWaitMsgState = want;
        }
    }

    // Both games wait for each other and everything sent was received:
    // nothing can ever arrive.
    if (peerWaits && sOutAcked == sOutNext && sWaitFrames >= BATTLE_WAIT_SHOW_FRAMES)
        sDeadlockFrames++;
    else
        sDeadlockFrames = 0;

    if ((u16)(sBattleFrame - sLastHeardFrame) >= LINK_DEAD_FRAMES || sDeadlockFrames >= DEADLOCK_FRAMES)
    {
        HideBattleWait();
        return TRUE;
    }
    return FALSE;
}

void RemoteBattle_GiveUpOnRemote(void)
{
    sRemoteAI = TRUE;
}

void RemoteBattle_ApplySeed(void)
{
    if (gRemoteHumanBattle)
    {
        gRngValue = sSeed;
        gAiRngValue = sSeed ^ 0x6D2B79F5;
    }
}

// Called as every attack begins. The random numbers restart from a value made
// of the shared seed, the turn and the action's place in it, so whatever one
// game spent on its own (a different animation, a lagging frame) cannot make
// the two games, or a watcher, roll different hits and critical hits later.
static bool8 ActionBase(u32 *out)
{
    u32 base;

    if (RemoteSpectate_IsWatching())
        base = gRecordedBattleRngSeed;
    else if (gRemoteHumanBattle)
        base = sSeed;
    else if (RemoteSpectate_Active())
        base = gRecordedBattleRngSeed;
    else
        return FALSE;

    base ^= 0x9E3779B9u;
    base = base * 2654435761u + gBattleResults.battleTurnCounter * 65599u;
    base = base * 2654435761u + gCurrentTurnActionNumber * 40503u + 12345u;
    *out = base;
    return TRUE;
}

// For the client's log: what each attack looked like in this game, so two
// logs show where two games first disagreed. data: [0-1] the random number
// state when the attack began (it differs if the games drew a different
// number of random numbers before), [2] attacker, [3] HP checksum of all
// battlers, [4] move, [5] 0.
static void LogAction(void)
{
    u8 data[6];
    u8 i;
    u8 sum = 0;

    for (i = 0; i < gBattlersCount && i < MAX_BATTLERS_COUNT; i++)
        sum ^= (gBattleMons[i].hp & 0xFF) ^ ((gBattleMons[i].hp >> 8) * 3);
    data[0] = gRngValue & 0xFF;
    data[1] = (gRngValue >> 8) & 0xFF;
    data[2] = gBattlerAttacker;
    data[3] = sum;
    data[4] = gCurrentMove & 0xFF;
    data[5] = 0;
    RemoteSocial_SendDebug(gBattleResults.battleTurnCounter, gCurrentTurnActionNumber, data);
}

void RemoteBattle_ReseedAction(void)
{
    u32 base;

    if (ActionBase(&base))
    {
        LogAction();
        gRngValue = base;
    }
}

// The critical hit roll does not touch the shared random numbers at all: it
// is worked out from the seed, the turn, the attack, who hits whom and which
// hit of a multi-hit move it is. Every game, and every watcher, gets the same
// answer for the same hit however the rest of the fight went on screen.
u16 RemoteBattle_CritRoll(void)
{
    u32 v;

    if (!ActionBase(&v))
        return Random();
    v = v * 2654435761u + gBattlerAttacker * 131u + gBattlerTarget * 17u;
    v = v * 2654435761u + gCurrentMove * 7u + gMultiHitCounter * 977u;
    v ^= v >> 15;
    v *= 2246822519u;
    v ^= v >> 13;
    {
        u8 data[6];

        data[0] = gBattlerAttacker;
        data[1] = gBattlerTarget;
        data[2] = (v >> 8) & 0xFF;
        data[3] = gCurrentMove & 0xFF;
        data[4] = gMultiHitCounter;
        data[5] = 1;
        RemoteSocial_SendDebug(gBattleResults.battleTurnCounter, gCurrentTurnActionNumber, data);
    }
    return (u16)(v >> 8);
}

void RemoteBattle_BattleTick(void)
{
    if (!gRemoteHumanBattle || sRole == ROLE_NONE)
    {
        RemoteSpectate_NpcTick();
        return;
    }

    sBattleFrame++;
    if (gBattleResults.battleTurnCounter != sLastTurnSeen
     && gBattlersCount == MAX_BATTLERS_COUNT)
    {
        u16 hash = gBattleResults.battleTurnCounter;
        u8 i;
        u8 slot;
        bool8 loaded = TRUE;

        // Only once every battler's Pokémon has been loaded.
        for (i = 0; i < gBattlersCount; i++)
        {
            if (gBattleMons[i].species == SPECIES_NONE)
                loaded = FALSE;
        }
        if (!loaded)
            goto hashDone;
        for (i = 0; i < gBattlersCount; i++)
        {
            u8 b = IsMirrored() ? (i ^ 1) : i;

            hash = hash * 31 + gBattleMons[b].hp + gBattleMons[b].species;
        }
        slot = gBattleResults.battleTurnCounter % HASH_TURNS;
        sHashTurn[slot] = gBattleResults.battleTurnCounter;
        sHashValue[slot] = hash;
        sHashUsed[slot] = TRUE;
        sLatestHashTurn = gBattleResults.battleTurnCounter;
        sHaveHash = TRUE;
        sLastTurnSeen = gBattleResults.battleTurnCounter;
    }
hashDone:
    RemoteSio_Tick();
    RemotePlayer_DrainBattleRx();
    if (RemoteSpectate_Active())
        RemoteSpectate_BroadcastTick();
    if (sBattleFrame % SYNC_PERIOD_FRAMES == 0)
        SendSync();
    if (sOutAcked != sOutNext && sBattleFrame % CHOICE_RESEND_FRAMES == 0)
    {
        if ((u8)(sResendCursor - sOutAcked) >= (u8)(sOutNext - sOutAcked))
            sResendCursor = sOutAcked;
        SendChoice(sResendCursor);
        sResendCursor++;
    }
}

// ---------------------------------------------------------------------------
// Per frame (overworld)
// ---------------------------------------------------------------------------

void RemoteBattle_Init(void)
{
    u8 i;

    for (i = 0; i < REMOTE_MAX_PLAYERS; i++)
    {
        sPeers[i].ready = FALSE;
        sPeers[i].readyTag = 0;
        sPeers[i].gotCount = 0;
        sPeers[i].asmTag = 0;
    }
    sSendValid = FALSE;
    sSendCursor = 0;
    sStageSlot = 0;
    sBurstLeft = 0;
}

bool8 RemoteBattle_AwaitingStartAck(void)
{
    return sAwaitingAck;
}

static void TickHostStart(void)
{
    if (!sAwaitingAck)
        return;
    if (sStartAcked)
    {
        sAwaitingAck = FALSE;
        return;
    }
    // The other player's team changed after this start was built (they just
    // finished a fight, say): rebuild the partner half of the party from the
    // new copy and send the start again under a new session, so the tags both
    // games compare are the real ones.
    if (!gMain.inBattle && sPartnerSlot < REMOTE_MAX_PLAYERS && sPeers[sPartnerSlot].ready
     && sPeers[sPartnerSlot].readyTag != sGuestTag && sStartWait > 20)
    {
        struct PeerTeam *peer = &sPeers[sPartnerSlot];
        u8 i;

        for (i = 0; i < TEAM_SIZE; i++)
        {
            gPlayerParty[TEAM_SIZE + i] = peer->mons[i];
            sExpBefore[i] = GetMonData(&peer->mons[i], MON_DATA_EXP);
        }
        CalculatePlayerPartyCount();
        for (i = 0; i < NAME_BYTES; i++)
            sPartnerName[i] = peer->name[i];
        sGuestTag = peer->readyTag;
        sSessionCounter++;
        if (sSessionCounter == 0)
            sSessionCounter = 1;
        sSession = sSessionCounter;
        sStartSentParts = 0;
        sCompParts = 0;
        sKeepSince = 0;
    }
    if (sStartWait % START_RESEND_FRAMES == 0)
        sStartSentParts = 0;
    if (sStartSentParts != 7)
        SendStart();
    if (++sStartWait >= START_TIMEOUT_FRAMES)
    {
        // Nobody answered: the fight goes ahead alone.
        sStartTimedOut = TRUE;
        UndoHostSetup();
    }
}

static bool8 GuestCanJoin(void)
{
    struct PeerTeam *peer = &sPeers[sStartSlot];

    if (gMain.inBattle)
        return FALSE;
    // Only a game that went to the same trainer itself joins: someone who
    // merely stands nearby is not pulled into the fight.
    if (!sYielded && !sInviteAccepted)
        return FALSE;
    if (gPlayerAvatar.tileTransitionState != T_NOT_MOVING)
        return FALSE;
    if (sTrainerA == 0 || sTrainerA >= TRAINERS_COUNT)
        return FALSE;
    // Both games must build the same teams.
    if (!sSendValid || sSendTag != sGuestTag)
        return FALSE;
    return peer->ready && peer->readyTag == sHostTag;
}

static void StartGuestBattle(void)
{
    struct PeerTeam *peer = &sPeers[sStartSlot];
    u8 i;

    gTrainerBattleOpponent_A = sTrainerA;
    gTrainerBattleOpponent_B = sTrainerB;
    gBattleTypeFlags = BATTLE_TYPE_TRAINER | BATTLE_TYPE_DOUBLE | BATTLE_TYPE_TWO_OPPONENTS
                     | BATTLE_TYPE_MULTI | BATTLE_TYPE_INGAME_PARTNER;
    gRemoteSplitTrainer = (sStartFlags & FLAG_SPLIT) != 0;
    sRematch = (sStartFlags & FLAG_REMATCH) != 0;

    // The same battle party as the host's: their team in front, mine behind.
    SavePlayerParty();
    for (i = 0; i < PARTY_SIZE; i++)
        ZeroMonData(&gPlayerParty[i]);
    for (i = 0; i < TEAM_SIZE; i++)
    {
        gPlayerParty[i] = peer->mons[i];
        gPlayerParty[TEAM_SIZE + i] = sSendMons[i];
    }
    CalculatePlayerPartyCount();
    sPickCount = sSendCount > TEAM_SIZE ? TEAM_SIZE : sSendCount;
    for (i = 0; i < TEAM_SIZE; i++)
        sPick[i] = sSendPick[i];

    for (i = 0; i < NAME_BYTES; i++)
        sPartnerName[i] = peer->name[i];
    sPartnerName[NAME_BYTES] = EOS;
    sPartnerGender = RemotePlayer_GetGender(sStartSlot);
    sPartnerLook = RemotePlayer_GetLook(sStartSlot);
    gPartnerTrainerId = TRAINER_STEVEN_PARTNER;
    BattleSetup_SetDefeatSpeech((u8 *)sSpeechA, (u8 *)sSpeechB);

    gRemoteBattleActive = TRUE;
    gRemoteHumanBattle = TRUE;
    ResetChoiceRings();
    sMoneyBefore = GetMoney(&gSaveBlock1Ptr->money);
    if (!sYielded)
    {
        sRealCallback = NULL;
        gMain.savedCallback = CB2_RemoteBattleDone;
        sWrapped = TRUE;
    }
    BattleSetup_StartRemoteGuestBattle();
}

static void TrySendDecline(void)
{
    u8 data[6];
    u8 i;

    for (i = 0; i < 6; i++)
        data[i] = 0;
    if (PushMessage(REMOTE_EVENT_BSTART, 2, 0, sDeclineSession, data))
        sDeclinePending = FALSE;
}

static void DeclineInvite(void)
{
    sInviteActive = FALSE;
    sLastSession = sStartSession;       // the same fight is not offered again
    sLastSessionSlot = sStartSlot;
    sStartParts = 0;
    sDeclineSession = sStartSession;
    sDeclinePending = TRUE;
    RemoteBattle_HideWaiting();
    UnlockPlayerFieldControls();
    TrySendDecline();
}

// This game is free to be asked: out in the field, not busy with anything,
// and it can build the same battle (same trainer, the teams the host chose).
EWRAM_DATA static u8 sInviteWhyLast = 0;     // the last blocker reported, plus one

// 0 = can be invited, otherwise why not (sent to the client's log).
static u8 InviteBlocker(void)
{
    struct PeerTeam *peer = &sPeers[sStartSlot];
    u8 gender;

    if (gMain.inBattle || gMain.callback2 != CB2_Overworld || ArePlayerFieldControlsLocked())
        return 1;
    if (gPlayerAvatar.tileTransitionState != T_NOT_MOVING)
        return 2;
    if (sTrainerA == 0 || sTrainerA >= TRAINERS_COUNT)
        return 3;
    if (!sSendValid)
        return 4;
    if (sSendTag != sGuestTag)
        return 5;       // the host has an old copy of this player's team
    if (!peer->ready)
        return 6;       // the host's team has not fully arrived
    if (peer->readyTag != sHostTag)
        return 7;       // the host's team changed since they chose
    if (!RemotePlayer_SlotIsNear(sStartSlot, PARTNER_MAX_DISTANCE + 2, &gender))
        return 8;
    return 0;
}

static bool8 CanBeInvited(void)
{
    u8 why = InviteBlocker();

    if (why + 1 != sInviteWhyLast)
    {
        u8 d[8] = {0};

        sInviteWhyLast = why + 1;
        d[0] = sSendTag;
        d[1] = sGuestTag;
        d[2] = sPeers[sStartSlot].readyTag;
        d[3] = sHostTag;
        d[4] = sStartSlot;
        RemoteSocial_SendDebug(0xF4, why, d);
    }
    return why == 0;
}

// "<host> is fighting <class> <name>! You joined in!" for the joining player.
static void BuildGuestIntro(void)
{
    struct PeerTeam *host = &sPeers[sStartSlot];
    const u8 *class = NULL;
    const u8 *name = NULL;

    if (sTrainerA != 0 && sTrainerA < TRAINERS_COUNT)
    {
        class = gTrainerClassNames[gTrainers[sTrainerA].trainerClass];
        name = gTrainers[sTrainerA].trainerName;
    }
    StringCopy(gStringVar4, host->name);
    StringAppend(gStringVar4, sText_IntroIsFighting);
    if (class != NULL)
    {
        StringAppend(gStringVar4, class);
        StringAppend(gStringVar4, sText_IntroSpace);
        StringAppend(gStringVar4, name);
    }
    StringAppend(gStringVar4, sText_IntroJoined);
}

static void TickGuest(void)
{
    if (sRole == ROLE_GUEST && sGuestAccepting)
    {
        // Tell the host, a few times, before this game leaves the overworld.
        if (sGuestAcceptAge % 4 == 0)
            SendSync();
        if (++sGuestAcceptAge >= GUEST_ACCEPT_FRAMES)
        {
            sGuestAccepting = FALSE;
            StartGuestBattle();
        }
        return;
    }

    if (sDeclinePending)
        TrySendDecline();

    if (sInviteActive)
    {
        if (sRole != ROLE_NONE || sStartParts != 3 || gMain.inBattle)
        {
            // The fight is gone (or this game is busy): drop the question.
            sInviteActive = FALSE;
            RemoteBattle_HideWaiting();
            UnlockPlayerFieldControls();
            return;
        }
        if (gMain.newKeys & A_BUTTON)
        {
            sInviteActive = FALSE;
            sInviteAccepted = TRUE;
        }
        else if ((gMain.newKeys & B_BUTTON) || ++sInviteAge >= INVITE_FRAMES)
        {
            DeclineInvite();
            return;
        }
        else
        {
            return;
        }
    }

    if (sRole != ROLE_NONE || sStartParts != 3)
        return;
    if (!sYielded && !sInviteAccepted)
    {
        if (++sGuestPendingAge > GUEST_PENDING_FRAMES)
        {
            sStartParts = 0;
            return;
        }
        // Somebody nearby started a fight: ask this player, once, if they
        // want to be the partner. Only the player the host picked is asked
        // (the host names them by team tag).
        if (CanBeInvited())
        {
            struct PeerTeam *host = &sPeers[sStartSlot];

            StringCopy(gStringVar4, host->name);
            StringAppend(gStringVar4, sText_InviteTail);
            sInviteActive = TRUE;
            sInviteAge = 0;
            LockPlayerFieldControls();
            RemoteBattle_ShowWaiting(3);
            PlaySE(SE_PIN);
        }
        return;
    }
    if (!GuestCanJoin())
        return;

    sRole = ROLE_GUEST;
    sSession = sStartSession;
    sLastSession = sStartSession;
    sLastSessionSlot = sStartSlot;
    sStartParts = 0;
    sGuestAccepting = TRUE;
    sGuestAcceptAge = 0;
    BuildGuestIntro();
    RemoteBattle_ShowWaiting(3);
    LockPlayerFieldControls();
}

static bool8 FindPartner(u8 *slot);

void RemoteBattle_Tick(void)
{
    sFrame++;
    if (!REMOTE_BATTLE_ENABLED)
        return;

    if (sFrame % REFRESH_PERIOD_FRAMES == 1 && !sAwaitingAck && !sGuestAccepting)
        RefreshSendBuffer();

#if REMOTE_PLAYER_LOOPBACK
    if (RemotePlayer_InLoopback())
    {
        // No link: the ghost's team is a copy of the local one.
        if (sFrame % REFRESH_PERIOD_FRAMES == 1 && sSendValid)
        {
            u8 i;

            for (i = 0; i < TEAM_SIZE; i++)
                sPeers[0].mons[i] = sSendMons[i];
            for (i = 0; i < NAME_BYTES; i++)
                sPeers[0].name[i] = sSendName[i];
            sPeers[0].ready = TRUE;
        }
        return;
    }
#endif

    if (sAwaitingNear)
    {
        u8 slot;

        if (FindPartner(&slot))
        {
            sAwaitingNear = FALSE;
            RemoteBattle_PrepareTrainerBattle();
        }
        else if (++sNearWait >= NEAR_TIMEOUT_FRAMES)
        {
            sAwaitingNear = FALSE;
            sNearGaveUp = TRUE;
            RemoteBattle_PrepareTrainerBattle();
        }
    }
    TickHostStart();
    TickGuest();
    TickJoinBanner();
    if (sStageSlot != 0 && ++sStageIdle > STAGE_IDLE_FRAMES)
        sStageSlot = 0;
    if (sSendValid && sFrame % (sBurstLeft != 0 ? CHUNK_BURST_FRAMES : CHUNK_PERIOD_FRAMES) == 0)
        SendNextChunk();
    SendPendingAwards();
}

// ---------------------------------------------------------------------------
// Starting a battle
// ---------------------------------------------------------------------------

static bool8 FindPartner(u8 *slot)
{
    u8 gender;

    if (sLockedSlot < REMOTE_MAX_PLAYERS && sPeers[sLockedSlot].ready && RemotePlayer_SlotIsNear(sLockedSlot, PARTNER_MAX_DISTANCE + 2, &gender))
    {
        *slot = sLockedSlot;
        sPartnerGender = gender;
        sPartnerLook = RemotePlayer_GetLook(*slot);
        return TRUE;
    }
    if (!RemotePlayer_FindNearby(PARTNER_MAX_DISTANCE, slot, &gender))
        return FALSE;
    if (!sPeers[*slot].ready)
        return FALSE;
    sPartnerGender = gender;
    sPartnerLook = RemotePlayer_GetLook(*slot);
    return TRUE;
}

// A single trainer can be split over both opponent slots when they have at
// least two Pokémon; two trainers need nothing.
static bool8 TrainerFitsPartnerBattle(void)
{
    if (gBattleTypeFlags & BATTLE_TYPE_TWO_OPPONENTS)
        return TRUE;
    if (gTrainerBattleOpponent_A == 0 || gTrainerBattleOpponent_A == TRAINER_SECRET_BASE)
        return FALSE;
    return gTrainers[gTrainerBattleOpponent_A].partySize >= 1;
}

bool8 RemoteBattle_ShouldRematch(void)
{
    u8 slot;
    u8 pick[TEAM_SIZE];

    if (!REMOTE_BATTLE_ENABLED)
        return FALSE;
    if (gTrainerBattleOpponent_A == 0 || gTrainerBattleOpponent_A == TRAINER_SECRET_BASE)
        return FALSE;
    if (!FindPartner(&slot) || BuildMyTeam(pick) == 0)
        return FALSE;

    sRematch = TRUE;
    sMoneyBefore = GetMoney(&gSaveBlock1Ptr->money);
    sLockedSlot = slot;
    return TRUE;
}

static void CB2_RemoteBattleDone(void)
{
    u8 i;
    bool8 guest = sRole == ROLE_GUEST;

    if (gRemoteBattleActive)
    {
        // The party in use was the battle party: put the player's Pokémon
        // back where they were, with what they earned.
        for (i = 0; i < PARTY_SIZE; i++)
            sBattleParty[i] = gPlayerParty[i];
        LoadPlayerParty();
        for (i = 0; i < sPickCount; i++)
            gPlayerParty[sPick[i]] = sBattleParty[guest ? TEAM_SIZE + i : i];

        // Against the game's partner, the partner's experience goes by message.
        // With a person, their own game earned it.
        if (!gRemoteHumanBattle && !RemotePlayer_InLoopback())
        {
            for (i = 0; i < TEAM_SIZE; i++)
            {
                if (GetMonData(&sBattleParty[TEAM_SIZE + i], MON_DATA_SPECIES) != SPECIES_NONE)
                    QueueAward(&sBattleParty[TEAM_SIZE + i], sExpBefore[i]);
            }
        }
    }

    // A fight against trainers already beaten pays like any other: the prize
    // is the game's own, for both players.
    sRematch = FALSE;

    // Whatever the prize was, nobody earns more than a trainer pays: a
    // jump past that is something gone wrong, so the money stays as it was.
    {
        u32 before = sMoneyBefore;
        u32 after = GetMoney(&gSaveBlock1Ptr->money);
        u8 d[6];

        d[0] = before; d[1] = before >> 8; d[2] = before >> 16;
        d[3] = after; d[4] = after >> 8; d[5] = after >> 16;
        if (after > before + 60000 || after > 999999)
        {
            SetMoney(&gSaveBlock1Ptr->money, sMoneyBefore);
            RemoteSocial_SendDebug(0xF9, 1, d);     // money out of range: put back
        }
        else if (after != before)
        {
            RemoteSocial_SendDebug(0xF9, 0, d);     // money changed by the fight
        }
    }

    if (guest)
        BattleSetup_SetDefeatSpeech(NULL, NULL);
    gRemoteBattleActive = FALSE;
    gRemoteSplitTrainer = FALSE;
    gRemoteHumanBattle = FALSE;
    sInviteAccepted = FALSE;
    sRole = ROLE_NONE;
    sRemoteAI = FALSE;
    sLockedSlot = REMOTE_MAX_PLAYERS;
    sWrapped = FALSE;

    if (sYielded)
    {
        // This game was inside the trainer's script: carry on with it.
        sYielded = FALSE;
        SetMainCallback2(sRealCallback);
    }
    else if (guest)
    {
        UnlockPlayerFieldControls();
        SetMainCallback2(gBattleOutcome == B_OUTCOME_WON ? CB2_ReturnToField : CB2_WhiteOut);
    }
    else
    {
        SetMainCallback2(sRealCallback);
    }
}

bool8 RemoteBattle_PrepareTrainerBattle(void)
{
    u8 slot;
    u8 i;
    struct PeerTeam *peer;
    bool8 human;

    gRemoteBattleActive = FALSE;
    gRemoteSplitTrainer = FALSE;
    gRemoteHumanBattle = FALSE;
    sRole = ROLE_NONE;
    sAwaitingAck = FALSE;
    sYielded = FALSE;
    sStartTimedOut = FALSE;
    sMoneyBefore = GetMoney(&gSaveBlock1Ptr->money);

    sAwaitingNear = FALSE;
    sNearGaveUp = FALSE;
    sKeepSince = 0;
    sCompDecisionLogged = 0;

    if (!REMOTE_BATTLE_ENABLED || !FindPartner(&slot) || !TrainerFitsPartnerBattle())
        goto finish;
    peer = &sPeers[slot];

    // With a person on the other end both games build the battle from the
    // team snapshots that were sent; otherwise the live party is used.
    human = !RemotePlayer_InLoopback() && sSendValid && peer->readyTag != 0;
    if (human)
    {
        sPickCount = sSendCount > TEAM_SIZE ? TEAM_SIZE : sSendCount;
        for (i = 0; i < TEAM_SIZE; i++)
            sPick[i] = sSendPick[i];
    }
    else
    {
        sPickCount = BuildMyTeam(sPick);
    }
    if (sPickCount == 0)
        goto finish;

    sFlagsBefore = gBattleTypeFlags;
    sTrainerBBefore = gTrainerBattleOpponent_B;
    if (!(gBattleTypeFlags & BATTLE_TYPE_TWO_OPPONENTS))
    {
        // One trainer plays both opponents.
        gTrainerBattleOpponent_B = gTrainerBattleOpponent_A;
        BattleSetup_CopyTrainerAToB();
        gRemoteSplitTrainer = TRUE;
        gBattleTypeFlags |= BATTLE_TYPE_DOUBLE | BATTLE_TYPE_TWO_OPPONENTS;
    }
    gBattleTypeFlags |= BATTLE_TYPE_MULTI | BATTLE_TYPE_INGAME_PARTNER;

    // The battle party: the player's three in front, the partner's behind.
    SavePlayerParty();
    for (i = 0; i < PARTY_SIZE; i++)
        ZeroMonData(&gPlayerParty[i]);
    for (i = 0; i < sPickCount; i++)
        gPlayerParty[i] = human ? sSendMons[i] : gSaveBlock1Ptr->playerParty[sPick[i]];
    for (i = 0; i < TEAM_SIZE; i++)
    {
        gPlayerParty[TEAM_SIZE + i] = peer->mons[i];
        sExpBefore[i] = GetMonData(&peer->mons[i], MON_DATA_EXP);
    }
    CalculatePlayerPartyCount();

    for (i = 0; i < NAME_BYTES; i++)
        sPartnerName[i] = peer->name[i];
    sPartnerName[NAME_BYTES] = EOS;
    gPartnerTrainerId = TRAINER_STEVEN_PARTNER;
    gRemoteBattleActive = TRUE;

    if (human)
    {
        // Ask the other game to run the same battle.
        sRole = ROLE_HOST;
        sSessionCounter++;
        if (sSessionCounter == 0)
            sSessionCounter = 1;
        sSession = sSessionCounter;
        sSeed = Random() | ((u32)Random() << 16);
        sHostTag = sSendTag;
        sGuestTag = peer->readyTag;
        sTrainerA = gTrainerBattleOpponent_A;
        sTrainerB = gTrainerBattleOpponent_B;
        sStartFlags = (gRemoteSplitTrainer ? FLAG_SPLIT : 0) | (sRematch ? FLAG_REMATCH : 0);
        sPartnerSlot = slot;
        sStartAcked = FALSE;
        sStartWait = 0;
        sAwaitingAck = TRUE;
        gRemoteHumanBattle = TRUE;
        ResetChoiceRings();
    }

finish:
    if (gRemoteBattleActive || sRematch)
    {
        if (!sWrapped)
        {
            sRealCallback = gMain.savedCallback;
            gMain.savedCallback = CB2_RemoteBattleDone;
            sWrapped = TRUE;
        }
    }
    return gRemoteBattleActive;
}

u8 RemoteBattle_GetTeamTag(void)
{
    return sSendValid ? sSendTag : 0;
}

static const u8 sVersusClass[] = _("TRAINER");

const u8 *RemoteBattle_VersusClassName(void)
{
    return sVersusClass;
}

u8 RemoteBattle_VersusTrainerPic(void)
{
    return sPartnerGender == FEMALE ? TRAINER_PIC_MAY : TRAINER_PIC_BRENDAN;
}

// The other player's team plays the opponent's side.
void RemoteBattle_FillVersusParty(void)
{
    u8 i;

    ZeroEnemyPartyMons();
    for (i = 0; i < SEND_SIZE; i++)
        gEnemyParty[i] = sVersusEnemy[i];
}

static void CB2_VersusDone(void)
{
    // A friendly battle: nothing that happened in it stays.
    LoadPlayerParty();
    CalculatePlayerPartyCount();
    SetMoney(&gSaveBlock1Ptr->money, sMoneyBefore);

    gRemoteHumanBattle = FALSE;
    gRemoteVersus = FALSE;
    gRemoteBattleActive = FALSE;
    sRole = ROLE_NONE;
    sRemoteAI = FALSE;
    gTrainerBattleOpponent_A = 0;
    gTrainerBattleOpponent_B = 0;
    SetMainCallback2(CB2_ReturnToFieldContinueScriptPlayMapMusic);
}

// A friendly battle is a double battle when both players have two or more
// Pokémon, otherwise a single battle.
bool8 RemoteBattle_VersusIsDouble(u8 mine, u8 theirs)
{
    return mine >= 2 && theirs >= 2;
}

bool8 RemoteBattle_BeginVersus(const struct VersusRequest *request)
{
    struct PeerTeam *peer;
    u8 i;

    if (!REMOTE_BATTLE_ENABLED || request->slot >= REMOTE_MAX_PLAYERS || gMain.inBattle)
        return FALSE;
    peer = &sPeers[request->slot];
    // Both games must build the battle from the teams both sides saw.
    if (!sSendValid || !peer->ready || request->myTag == 0
     || sSendTag != request->myTag || peer->readyTag != request->peerTag)
        return FALSE;

    for (i = 0; i < SEND_SIZE; i++)
        sVersusEnemy[i] = peer->mons[i];
    for (i = 0; i < NAME_BYTES; i++)
        sPartnerName[i] = peer->name[i];
    sPartnerName[NAME_BYTES] = EOS;
    sPartnerGender = RemotePlayer_GetGender(request->slot);
    sPartnerLook = RemotePlayer_GetLook(request->slot);
    sMoneyBefore = GetMoney(&gSaveBlock1Ptr->money);

    SavePlayerParty();
    for (i = 0; i < PARTY_SIZE; i++)
        ZeroMonData(&gPlayerParty[i]);
    for (i = 0; i < SEND_SIZE; i++)
        gPlayerParty[i] = sSendMons[i];
    CalculatePlayerPartyCount();

    RemoteSpectate_ResetSender();
    sRole = request->requester ? ROLE_HOST : ROLE_GUEST;
    sSession = request->session;
    sSeed = request->seed;
    sPartnerSlot = request->slot;
    sAwaitingAck = FALSE;
    sStartAcked = TRUE;
    ResetChoiceRings();
    gRemoteBattleActive = FALSE;
    gRemoteSplitTrainer = FALSE;
    gRemoteHumanBattle = TRUE;
    gRemoteVersus = TRUE;

    gTrainerBattleOpponent_A = TRAINER_SAWYER_1;
    gTrainerBattleOpponent_B = 0;
    gBattleTypeFlags = BATTLE_TYPE_TRAINER;
    {
        u8 theirCount = 0;

        for (i = 0; i < SEND_SIZE; i++)
            theirCount += GetMonData(&sVersusEnemy[i], MON_DATA_SPECIES) != SPECIES_NONE;
        if (RemoteBattle_VersusIsDouble(sSendCount, theirCount))
            gBattleTypeFlags |= BATTLE_TYPE_DOUBLE;
    }
    gMain.savedCallback = CB2_VersusDone;
    LockPlayerFieldControls();
    ScriptContext_Stop();
    CreateBattleStartTask(B_TRANSITION_BLUR, 0);
    return TRUE;
}

const u8 *RemoteBattle_GetNameOfSlot(u8 slot)
{
    if (slot >= REMOTE_MAX_PLAYERS || !sPeers[slot].ready)
        return NULL;
    return sPeers[slot].name;
}

const u8 *RemoteBattle_GetPartnerName(void)
{
    return sPartnerName;
}

// The other player's look for the trainer shown as the opponent in a
// friendly battle.
u8 RemoteBattle_GetVersusLook(void)
{
    return gRemoteVersus ? sPartnerLook : 0;
}

u8 RemoteBattle_GetPartnerLook(void)
{
    return gRemoteBattleActive ? sPartnerLook : 0;
}

// The look of whoever owns this battler. In a fight together the host stands
// at battler 0 and the guest at battler 2 in both games.
u8 RemoteBattle_GetLookOfBattler(u8 battler)
{
    if (RemoteSpectate_IsWatching())
        return battler == 0 ? RemoteSpectate_Side0Look() : sPartnerLook;
    if (!gRemoteBattleActive)
        return PlayerLook_Pack();
    if (RemoteBattle_IsCoopFight())
        return IsLocalBattler(battler) ? PlayerLook_Pack() : sPartnerLook;
    return battler == 0 ? PlayerLook_Pack() : sPartnerLook;
}

u8 RemoteBattle_GetPartnerBackPic(void)
{
    if (gRemoteBattleActive)
        return sPartnerGender == FEMALE ? TRAINER_BACK_PIC_MAY : TRAINER_BACK_PIC_BRENDAN;
    return TRAINER_BACK_PIC_STEVEN;
}

// The other player's phrase (0 start, 1 won, 2 lost) as battle text, in
// gStringVar4. Their words are shown as they chose them at their PC.
void RemoteBattle_VersusPhraseToString(u8 which)
{
    if (!gRemoteHumanBattle)
    {
        // A spectator is told the opponent's "won" and "lost" phrases.
        if (which == 1 || which == 2)
        {
            // What the loser says first, then what the winner says. The
            // watched player is the one whose own phrase comes second.
            u8 second[128];
            u8 *end;

            FrontierSpeechToString(sSpecOwnPhrases[which == 2 ? 0 : 1]);
            StringCopyN(second, gStringVar4, sizeof(second) - 1);
            second[sizeof(second) - 1] = EOS;
            FrontierSpeechToString(sSpecPhrases[which - 1]);
            if (second[0] != EOS)
            {
                end = gStringVar4 + StringLength(gStringVar4);
                *end++ = CHAR_PROMPT_CLEAR;
                StringCopy(end, second);
            }
        }
        else
            gStringVar4[0] = EOS;
        return;
    }
    if (sPartnerSlot < REMOTE_MAX_PLAYERS && which < PHRASE_COUNT && sPeers[sPartnerSlot].ready)
        FrontierSpeechToString(sPeers[sPartnerSlot].phrases[which]);
    else
        gStringVar4[0] = EOS;
}
