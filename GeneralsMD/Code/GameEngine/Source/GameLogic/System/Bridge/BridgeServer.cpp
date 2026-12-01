#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameLogic/System/Bridge/BridgeServer.h"

#include "Common/BuildAssistant.h"
#include "Common/Energy.h"
#include "Common/MessageStream.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/Team.h"
#include "Common/ThingFactory.h"
#include "Common/ThingTemplate.h"
#include "Common/Upgrade.h"
#include "GameLogic/Damage.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Module/AIUpdate.h"
#include "GameLogic/Module/BodyModule.h"
#include "GameLogic/Module/ProductionUpdate.h"
#include "GameLogic/Module/StealthUpdate.h"
#include "GameLogic/Object.h"
#include "GameLogic/PartitionManager.h"
#include "GameLogic/TerrainLogic.h"

#include <map>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The bridge listens on the loopback interface only, so nothing outside this
// machine can reach it.
static const unsigned short BRIDGE_PORT = 8123;

BridgeServer *TheBridgeServer = nullptr;

namespace
{
    // Sentinel for "no snapshot has been taken yet" in this match. Using a real
    // value (rather than 0) keeps frame 0 from being mistaken for "not sampled".
    const unsigned int BRIDGE_NO_FRAME = (unsigned int)-1;

    // snprintf wrapper that never lets the running length run past the buffer.
    // snprintf reports the length it would have written, so a truncated result
    // is clamped here instead of being trusted.
    void appendFormat(char *out, int outSize, int &length, const char *format, ...)
    {
        if (out == nullptr || length < 0 || length >= outSize)
            return;

        int remaining = outSize - length;
        va_list args;
        va_start(args, format);
        int written = vsnprintf(out + length, remaining, format, args);
        va_end(args);

        if (written < 0)
            return;

        if (written >= remaining)
            length = outSize - 1;	// truncated; keep the terminator valid
        else
            length += written;
    }

    // Copy a name into dst keeping printable ASCII only. Any quote, backslash or
    // non-printable byte becomes '_' so an unexpected byte can never break out
    // of the JSON string it is written into.
    void sanitizeName(const char *src, char *dst, int dstSize)
    {
        int i = 0;
        if (dst == nullptr || dstSize <= 0)
            return;

        if (src != nullptr)
        {
            for (; src[i] != 0 && i < dstSize - 1; ++i)
            {
                unsigned char c = (unsigned char)src[i];
                if (c == '"' || c == '\\' || c < 0x20 || c > 0x7e)
                    dst[i] = '_';
                else
                    dst[i] = (char)c;
            }
        }
        dst[i] = 0;
    }

    // Upper bound on how many objects one radius action (heal/destroy/own) may
    // touch in a single request.
    enum { BRIDGE_MAX_TARGETS = 256 };

    // Upper bounds on the additive /state sections, so the reply body stays
    // bounded no matter how large the match grows.
    enum { BRIDGE_MAX_UPGRADES    = 256 };   // completed upgrades listed per player
    enum { BRIDGE_MAX_PRODUCERS   = 128 };   // producer objects listed under "prod"
    enum { BRIDGE_MAX_QUEUE_ITEMS = 16 };    // queue entries listed per producer
    enum { BRIDGE_MAX_BUILDABLE   = 1024 };  // buildable template names listed

    // Capacity that one owned "house" adds to the DERIVED housing figure. This
    // is our own model, not an engine fact -- the engine has no population or
    // housing concept at all. It exists only so an external brain has a single
    // growth-limit number to reason about; tune it here, in one place.
    enum { BRIDGE_HOUSING_PER_HOUSE = 5 };

    // Upper bound on one money amount accepted by k=funds / k=setfunds, so a
    // 64-bit "long" parsed from the query can never overflow the engine's
    // 32-bit UnsignedInt cash. Far above any real match balance.
    enum { BRIDGE_MAX_AMOUNT = 1000000000 };

    // Name of a LegalBuildCode, so a caller gets the engine's own reason rather
    // than a guess. The enum order is BuildAssistant.h:86-96.
    const char *legalBuildCodeName(LegalBuildCode code)
    {
        switch (code)
        {
        case LBC_OK:                     return "LBC_OK";
        case LBC_RESTRICTED_TERRAIN:     return "LBC_RESTRICTED_TERRAIN";
        case LBC_NOT_FLAT_ENOUGH:        return "LBC_NOT_FLAT_ENOUGH";
        case LBC_OBJECTS_IN_THE_WAY:     return "LBC_OBJECTS_IN_THE_WAY";
        case LBC_NO_CLEAR_PATH:          return "LBC_NO_CLEAR_PATH";
        case LBC_SHROUD:                 return "LBC_SHROUD";
        case LBC_TOO_CLOSE_TO_SUPPLIES:  return "LBC_TOO_CLOSE_TO_SUPPLIES";
        case LBC_GENERIC_FAILURE:        return "LBC_GENERIC_FAILURE";
        default:                         return "LBC_GENERIC_FAILURE";
        }
    }

    // Name of a CanMakeType. The enum order is BuildAssistant.h:72-81.
    const char *canMakeTypeName(CanMakeType cmt)
    {
        switch (cmt)
        {
        case CANMAKE_OK:                    return "CANMAKE_OK";
        case CANMAKE_NO_PREREQ:             return "CANMAKE_NO_PREREQ";
        case CANMAKE_NO_MONEY:              return "CANMAKE_NO_MONEY";
        case CANMAKE_FACTORY_IS_DISABLED:   return "CANMAKE_FACTORY_IS_DISABLED";
        case CANMAKE_QUEUE_FULL:            return "CANMAKE_QUEUE_FULL";
        case CANMAKE_PARKING_PLACES_FULL:   return "CANMAKE_PARKING_PLACES_FULL";
        case CANMAKE_MAXED_OUT_FOR_PLAYER:  return "CANMAKE_MAXED_OUT_FOR_PLAYER";
        default:                            return "CANMAKE_NO_PREREQ";
        }
    }

    // The flag set the game's own placement UI passes to isLocationLegalToBuild
    // -- copied from PlaceEventTranslator.cpp:230-236.
    const UnsignedInt BRIDGE_BUILD_FLAGS =
        BuildAssistant::USE_QUICK_PATHFIND |
        BuildAssistant::TERRAIN_RESTRICTIONS |
        BuildAssistant::CLEAR_PATH |
        BuildAssistant::NO_OBJECT_OVERLAP |
        BuildAssistant::SHROUD_REVEALED |
        BuildAssistant::IGNORE_STEALTHED |
        BuildAssistant::FAIL_STEALTHED_WITHOUT_FEEDBACK;

    // Fill targets[] with the ids a heal/destroy/own request should act on.
    // Without a radius, that is the caller's listed ids (already filtered to the
    // issuing player's). With a radius, that is every object of the issuing
    // player within that distance (2D) of the first listed id's position.
    int collectOwnedTargets(Int playerIndex, const ObjectID *listed, int listedCount,
        Bool useRadius, Real radius, ObjectID *targets, int maxTargets)
    {
        int count = 0;
        int i;

        if (!useRadius)
        {
            for (i = 0; i < listedCount && count < maxTargets; ++i)
                targets[count++] = listed[i];
            return count;
        }

        if (TheGameLogic == nullptr || listedCount <= 0)
            return 0;

        Object *center = TheGameLogic->findObjectByID(listed[0]);
        if (center == nullptr)
            return 0;

        const Coord3D *centerPos = center->getPosition();
        const Real radiusSq = radius * radius;

        Object *obj = TheGameLogic->getFirstObject();
        while (obj != nullptr && count < maxTargets)
        {
            Object *next = obj->getNextObject();
            Player *owner = obj->getControllingPlayer();
            if (owner != nullptr && owner->getPlayerIndex() == playerIndex)
            {
                const Coord3D *pos = obj->getPosition();
                if (pos != nullptr)
                {
                    Real dx = pos->x - centerPos->x;
                    Real dy = pos->y - centerPos->y;
                    if (dx * dx + dy * dy <= radiusSq)
                        targets[count++] = obj->getID();
                }
            }
            obj = next;
        }

        return count;
    }

    // ---- build-spot scanning ------------------------------------------------
    // Upper bound on the candidate points one k=scan / k=bestspot request may
    // evaluate. This bounds both the work per frame and the reply size.
    enum { BRIDGE_SCAN_MAX = 400 };

    // One examined candidate point and the engine's verdict for it.
    struct BridgeScanHit
    {
        float x;
        float y;
        int   code;    // LegalBuildCode
        int   shroud;  // CellShroudStatus, or -1 when unknown
    };

    // Name of a CellShroudStatus (GameCommon.h:156): clear/fogged/shrouded.
    const char *cellShroudName(int status)
    {
        switch (status)
        {
        case CELLSHROUD_CLEAR:    return "clear";
        case CELLSHROUD_FOGGED:   return "fogged";
        case CELLSHROUD_SHROUDED: return "shrouded";
        default:                  return "unknown";
        }
    }

    // Walk a square grid clipped to the circle (centerX,centerY,radius) at the
    // given step, and for every candidate ask the engine's own build-legality
    // check (the same call and flags the placement UI uses). Points that are
    // LBC_OK go to legalHits, the rest to illegalHits; each carries the cell's
    // shroud status for the observed player. Returns how many candidates were
    // evaluated (always <= maxPoints).
    int scanBuildCircle(Object *builder, Player *player, const ThingTemplate *tpl,
        Real centerX, Real centerY, Real radius, Real step,
        BridgeScanHit *legalHits, int &legalCount,
        BridgeScanHit *illegalHits, int &illegalCount,
        int maxPoints)
    {
        legalCount = 0;
        illegalCount = 0;

        if (TheBuildAssistant == nullptr || builder == nullptr || tpl == nullptr || step <= 0.0f)
            return 0;

        const Real radiusSq = radius * radius;
        const Int playerIndex = (player != nullptr) ? player->getPlayerIndex() : -1;

        int evaluated = 0;
        Real dx;
        for (dx = -radius; dx <= radius && evaluated < maxPoints; dx += step)
        {
            Real dy;
            for (dy = -radius; dy <= radius && evaluated < maxPoints; dy += step)
            {
                // Only points inside the circle are candidates.
                if (dx * dx + dy * dy > radiusSq)
                    continue;

                Coord3D pos;
                pos.x = centerX + dx;
                pos.y = centerY + dy;
                pos.z = 0;

                LegalBuildCode code = TheBuildAssistant->isLocationLegalToBuild(&pos, tpl, 0.0f,
                    BRIDGE_BUILD_FLAGS, builder, player);
                ++evaluated;

                // Cell shroud for the observed player (the "revealed area" view).
                int shroud = -1;
                if (ThePartitionManager != nullptr && playerIndex >= 0)
                {
                    Int cellX = 0;
                    Int cellY = 0;
                    ThePartitionManager->worldToCell(pos.x, pos.y, &cellX, &cellY);
                    shroud = (int)ThePartitionManager->getShroudStatusForPlayer(playerIndex, cellX, cellY);
                }

                if (code == LBC_OK)
                {
                    if (legalCount < maxPoints)
                    {
                        legalHits[legalCount].x = pos.x;
                        legalHits[legalCount].y = pos.y;
                        legalHits[legalCount].code = (int)code;
                        legalHits[legalCount].shroud = shroud;
                        ++legalCount;
                    }
                }
                else
                {
                    if (illegalCount < maxPoints)
                    {
                        illegalHits[illegalCount].x = pos.x;
                        illegalHits[illegalCount].y = pos.y;
                        illegalHits[illegalCount].code = (int)code;
                        illegalHits[illegalCount].shroud = shroud;
                        ++illegalCount;
                    }
                }
            }
        }

        return evaluated;
    }

    // Health as a 0..1 ratio. getMaxHealth() can be zero for a few effect
    // objects, so the division is guarded and reports 0.0 rather than a NaN.
    Real objectHealthRatio(Object *obj)
    {
        if (obj == nullptr)
            return 0.0f;

        BodyModuleInterface *body = obj->getBodyModule();
        if (body == nullptr)
            return 0.0f;

        Real maxHealth = body->getMaxHealth();
        if (maxHealth <= 0.0f)
            return 0.0f;

        Real health = body->getHealth();
        if (health < 0.0f)
            health = 0.0f;
        if (health > maxHealth)
            health = maxHealth;		// a few modules over-heal; clamp for sane output

        return health / maxHealth;
    }

    // ---- narrow ASCII copies for JSON --------------------------------------
    // Player display names and general names are UnicodeString while the bridge
    // speaks ASCII. Anything outside printable ASCII becomes '?', and the two
    // characters that would break a JSON string are neutralised.
    void narrowAscii(const UnicodeString &src, char *dst, int dstSize)
    {
        if (dst == nullptr || dstSize <= 0)
            return;
        int at = 0;
        const WideChar *s = src.str();
        for (int i = 0; s != nullptr && s[i] != 0 && at < dstSize - 1; ++i)
        {
            unsigned int c = (unsigned int)s[i];
            if (c == '"' || c == '\\')
                c = '\'';
            dst[at++] = (c >= 32 && c < 127) ? (char)c : '?';
        }
        dst[at] = 0;
    }

    void narrowAscii(const AsciiString &src, char *dst, int dstSize)
    {
        if (dst == nullptr || dstSize <= 0)
            return;
        int at = 0;
        const char *s = src.str();
        while (s != nullptr && *s != 0 && at < dstSize - 1)
        {
            unsigned int c = (unsigned char)*s++;
            if (c == '"' || c == '\\')
                c = '\'';
            dst[at++] = (c >= 32 && c < 127) ? (char)c : '?';
        }
        dst[at] = 0;
    }

    // ---- unit activity ------------------------------------------------------
    // A short, stable category for an AI state (AIStateMachine.h:58). It returns
    // nullptr for any state we are not willing to categorise, so the caller
    // emits the raw enum name instead of guessing a bucket.
    const char *activityCategory(AIStateType state)
    {
        switch (state)
        {
        case AI_IDLE:
        case AI_WAIT:                                        return "idle";

        case AI_MOVE_TO:
        case AI_FOLLOW_WAYPOINT_PATH_AS_TEAM:
        case AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS:
        case AI_FOLLOW_WAYPOINT_PATH_AS_TEAM_EXACT:
        case AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS_EXACT:
        case AI_FOLLOW_PATH:
        case AI_FOLLOW_EXITPRODUCTION_PATH:
        case AI_MOVE_OUT_OF_THE_WAY:
        case AI_MOVE_AND_TIGHTEN:
        case AI_ATTACK_MOVE_TO:
        case AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS:
        case AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_TEAM:
        case AI_MOVE_AWAY_FROM_REPULSORS:
        case AI_WANDER:
        case AI_WANDER_IN_PLACE:
        case AI_PANIC:                                       return "moving";

        case AI_ATTACK_POSITION:
        case AI_ATTACK_OBJECT:
        case AI_FORCE_ATTACK_OBJECT:
        case AI_ATTACK_AND_FOLLOW_OBJECT:
        case AI_ATTACK_SQUAD:
        case AI_ATTACK_AREA:
        case AI_GUARD_RETALIATE:                             return "attacking";

        case AI_GUARD:
        case AI_GUARD_TUNNEL_NETWORK:                        return "guarding";

        case AI_HUNT:                                        return "hunting";
        case AI_DEAD:                                        return "dead";
        case AI_BUSY:                                        return "busy";

        default:                                             return nullptr;
        }
    }

    // The raw AIStateType identifier, used when no category is asserted. Every
    // enumerator is listed so the fallback is the engine's own name, never a
    // made-up bucket.
    const char *aiStateTypeRawName(AIStateType state)
    {
        switch (state)
        {
        case AI_IDLE:                                        return "AI_IDLE";
        case AI_MOVE_TO:                                     return "AI_MOVE_TO";
        case AI_FOLLOW_WAYPOINT_PATH_AS_TEAM:                return "AI_FOLLOW_WAYPOINT_PATH_AS_TEAM";
        case AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS:         return "AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS";
        case AI_FOLLOW_WAYPOINT_PATH_AS_TEAM_EXACT:          return "AI_FOLLOW_WAYPOINT_PATH_AS_TEAM_EXACT";
        case AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS_EXACT:   return "AI_FOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS_EXACT";
        case AI_FOLLOW_PATH:                                 return "AI_FOLLOW_PATH";
        case AI_FOLLOW_EXITPRODUCTION_PATH:                  return "AI_FOLLOW_EXITPRODUCTION_PATH";
        case AI_WAIT:                                        return "AI_WAIT";
        case AI_ATTACK_POSITION:                             return "AI_ATTACK_POSITION";
        case AI_ATTACK_OBJECT:                               return "AI_ATTACK_OBJECT";
        case AI_FORCE_ATTACK_OBJECT:                         return "AI_FORCE_ATTACK_OBJECT";
        case AI_ATTACK_AND_FOLLOW_OBJECT:                    return "AI_ATTACK_AND_FOLLOW_OBJECT";
        case AI_DEAD:                                        return "AI_DEAD";
        case AI_DOCK:                                        return "AI_DOCK";
        case AI_ENTER:                                       return "AI_ENTER";
        case AI_GUARD:                                       return "AI_GUARD";
        case AI_HUNT:                                        return "AI_HUNT";
        case AI_WANDER:                                      return "AI_WANDER";
        case AI_PANIC:                                       return "AI_PANIC";
        case AI_ATTACK_SQUAD:                                return "AI_ATTACK_SQUAD";
        case AI_GUARD_TUNNEL_NETWORK:                        return "AI_GUARD_TUNNEL_NETWORK";
        case AI_GET_REPAIRED:                                return "AI_GET_REPAIRED";
        case AI_MOVE_OUT_OF_THE_WAY:                         return "AI_MOVE_OUT_OF_THE_WAY";
        case AI_MOVE_AND_TIGHTEN:                            return "AI_MOVE_AND_TIGHTEN";
        case AI_MOVE_AND_EVACUATE:                           return "AI_MOVE_AND_EVACUATE";
        case AI_MOVE_AND_EVACUATE_AND_EXIT:                  return "AI_MOVE_AND_EVACUATE_AND_EXIT";
        case AI_MOVE_AND_DELETE:                             return "AI_MOVE_AND_DELETE";
        case AI_ATTACK_AREA:                                 return "AI_ATTACK_AREA";
        case AI_HACK_INTERNET:                               return "AI_HACK_INTERNET";
        case AI_ATTACK_MOVE_TO:                              return "AI_ATTACK_MOVE_TO";
        case AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS:   return "AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_INDIVIDUALS";
        case AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_TEAM:          return "AI_ATTACKFOLLOW_WAYPOINT_PATH_AS_TEAM";
        case AI_FACE_OBJECT:                                 return "AI_FACE_OBJECT";
        case AI_FACE_POSITION:                               return "AI_FACE_POSITION";
        case AI_RAPPEL_INTO:                                 return "AI_RAPPEL_INTO";
        case AI_COMBATDROP:                                  return "AI_COMBATDROP";
        case AI_EXIT:                                        return "AI_EXIT";
        case AI_PICK_UP_CRATE:                               return "AI_PICK_UP_CRATE";
        case AI_MOVE_AWAY_FROM_REPULSORS:                    return "AI_MOVE_AWAY_FROM_REPULSORS";
        case AI_WANDER_IN_PLACE:                             return "AI_WANDER_IN_PLACE";
        case AI_BUSY:                                        return "AI_BUSY";
        case AI_EXIT_INSTANTLY:                              return "AI_EXIT_INSTANTLY";
        case AI_GUARD_RETALIATE:                             return "AI_GUARD_RETALIATE";
        default:                                             return "AI_UNKNOWN";
        }
    }

    // Append one object as a JSON fragment. withSeen adds the fog qualifier that
    // enemy_known entries carry; own entries omit it.
    void appendObjectFragment(char *out, int outSize, int &length, Object *obj, Bool withSeen, const char *seen)
    {
        if (obj == nullptr)
            return;

        const Coord3D *pos = obj->getPosition();
        Real x = (pos != nullptr) ? pos->x : 0.0f;
        Real y = (pos != nullptr) ? pos->y : 0.0f;
        Real hp = objectHealthRatio(obj);
        int isBuilding = obj->isKindOf(KINDOF_STRUCTURE) ? 1 : 0;

        // Coarse class for the caller: neutral immobile / always-visible objects
        // are map scenery (trees, rocks, neutral decorations), any other structure
        // is a building, everything else is a unit. The existing "b" flag is left
        // untouched for compatibility.
        const char *kind = "unit";
        if ((obj->isKindOf(KINDOF_ALWAYS_VISIBLE) || obj->isKindOf(KINDOF_IMMOBILE)) && obj->isNeutralControlled())
            kind = "scenery";
        else if (obj->isKindOf(KINDOF_STRUCTURE))
            kind = "building";

        char typeName[48];
        const ThingTemplate *tpl = obj->getTemplate();
        sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", typeName, (int)sizeof(typeName));

        // Veterancy: the engine's own level (Object.h:238), a small integer with
        // 0=REGULAR, 1=VETERAN, 2=ELITE, 3=HEROIC (GameCommon.h:197).
        int veterancy = (int)obj->getVeterancyLevel();

        // Activity: derived from the object's AI state machine (AIUpdate.h:377,
        // AIStateMachine.h:58). "none" when the object has no AI; otherwise a
        // short category, or the raw enum name when no category is asserted.
        // A live AI always owns a state machine (AIUpdate.cpp:620-631), so the
        // state is read whenever the AI interface exists -- the same assumption
        // the engine's own AI code makes.
        AIUpdateInterface *ai = obj->getAI();
        const char *activity = "none";
        if (ai != nullptr)
        {
            AIStateType state = ai->getAIStateType();
            const char *category = activityCategory(state);
            activity = (category != nullptr) ? category : aiStateTypeRawName(state);
        }

        // Current attack target (AIUpdate.h:536): present only when the AI holds
        // a live victim, so an idle/guarding unit carries no "tgt" key.
        int targetID = -1;
        if (ai != nullptr)
        {
            Object *victim = ai->getCurrentVictim();
            if (victim != nullptr)
                targetID = (int)victim->getID();
        }

        // Fog rule: a "fogged" entry is an object the observed player saw before
        // but cannot see now. Reporting its *current* activity or attack target
        // would tell the player what an invisible enemy is doing right now, so
        // those two live fields are emitted only when the entry is "clear" (or
        // for the player's own objects, which are always fully visible). This is
        // the operator's hard "never see through fog" rule.
        Bool includeLive = TRUE;
        if (withSeen && (seen == nullptr || strcmp(seen, "clear") != 0))
            includeLive = FALSE;

        appendFormat(out, outSize, length,
            "{\"id\":%d,\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"hp\":%.2f,\"b\":%d,\"k\":\"%s\",\"v\":%d",
            (int)obj->getID(), typeName, (double)x, (double)y, (double)hp, isBuilding, kind,
            veterancy);

        if (includeLive)
            appendFormat(out, outSize, length, ",\"act\":\"%s\"", activity);

        if (includeLive && targetID >= 0)
            appendFormat(out, outSize, length, ",\"tgt\":%d", targetID);

        if (withSeen)
            appendFormat(out, outSize, length, ",\"seen\":\"%s\"}", seen);
        else
            appendFormat(out, outSize, length, "}");
    }

    // Copy the value of one "key=value" pair out of a bounded query string
    // (the part of the request after '?', with no trailing space or CRLF).
    // Returns TRUE only when the key is present; an empty value is still a hit.
    Bool queryGetValue(const char *query, int queryLength, const char *key, char *outValue, int outValueSize)
    {
        if (outValue != nullptr && outValueSize > 0)
            outValue[0] = 0;

        if (query == nullptr || key == nullptr || outValue == nullptr || outValueSize <= 0 || queryLength <= 0)
            return FALSE;

        const int keyLength = (int)strlen(key);
        int tokenStart = 0;

        while (tokenStart < queryLength)
        {
            // A token runs from tokenStart up to the next '&' (or the end).
            int tokenEnd = tokenStart;
            while (tokenEnd < queryLength && query[tokenEnd] != '&')
                ++tokenEnd;

            // Locate the '=' inside this token, if any.
            int equalsAt = -1;
            int scan;
            for (scan = tokenStart; scan < tokenEnd; ++scan)
            {
                if (query[scan] == '=')
                {
                    equalsAt = scan;
                    break;
                }
            }

            if (equalsAt >= 0 && (equalsAt - tokenStart) == keyLength &&
                strncmp(query + tokenStart, key, keyLength) == 0)
            {
                int valueStart = equalsAt + 1;
                int valueLength = tokenEnd - valueStart;
                if (valueLength > outValueSize - 1)
                    valueLength = outValueSize - 1;
                memcpy(outValue, query + valueStart, valueLength);
                outValue[valueLength] = 0;
                return TRUE;
            }

            tokenStart = tokenEnd + 1;
        }

        return FALSE;
    }

    // Strict decimal integer parse: the whole string must be a number.
    Bool parseLongValue(const char *text, long &outValue)
    {
        if (text == nullptr || text[0] == 0)
            return FALSE;

        char *end = nullptr;
        long parsed = strtol(text, &end, 10);
        if (end == text || end == nullptr || *end != 0)
            return FALSE;

        outValue = parsed;
        return TRUE;
    }

    // Strict real parse that also rejects NaN and infinities, so a bad /order
    // coordinate can never reach the logic as a non-finite position.
    Bool parseRealValue(const char *text, Real &outValue)
    {
        if (text == nullptr || text[0] == 0)
            return FALSE;

        char *end = nullptr;
        double parsed = strtod(text, &end);
        if (end == text || end == nullptr || *end != 0)
            return FALSE;

        if (parsed != parsed)			// NaN
            return FALSE;
        if (parsed > 1.0e30 || parsed < -1.0e30)	// +/- infinity or absurd magnitude
            return FALSE;

        outValue = (Real)parsed;
        return TRUE;
    }

    // ---- previous-refresh snapshot used to derive created/destroyed/damaged ----
    // It stores plain values (never Object pointers): an object can be destroyed
    // between two refreshes, so the event for it must be built from remembered
    // data, not from a dangling pointer.
    struct PrevEntry
    {
        float hp;
        float x;
        float y;
        char  type[48];
        int   by;             // attacker ObjectID at snapshot time, or -1
        char  byType[48];     // attacker template name, empty when unknown
    };

    typedef std::map<unsigned int, PrevEntry> SnapshotMap;

    SnapshotMap  s_prevSnapshot;                  // cleared by init() / player change
    unsigned int s_prevFrame = BRIDGE_NO_FRAME;   // frame of the last snapshot

    // ========================================================================
    // ESPIONAGE -- spies and counter-intelligence (the stealth layer for /order)
    // ========================================================================
    // This whole block is the single source of truth for the espionage balance
    // and its bounded state. Nothing here touches the engine's own RNG: the
    // detection roll is a pure integer hash of (tick, searcher, spy id, power,
    // level), so a sweep is deterministic, testable and cannot desync anything.
    //
    // A "spy" is honest engine vocabulary, not a new engine concept: a unit
    // whose template carries the engine's StealthUpdate module (see
    // notes/plan-espionage-report.md and the design doc). "Marking" a spy only
    // records it here and -- for a template that actually has the module --
    // engages that module via StealthUpdate::receiveGrant (StealthUpdate.h:144)
    // so the unit is physically stealthed. Detection is a probabilistic tool
    // over those records, separate from the engine's own StealthDetectorUpdate.
    enum
    {
        BRIDGE_ESPIONAGE_MIN_LEVEL        = 1,
        BRIDGE_ESPIONAGE_MAX_LEVEL        = 5,
        BRIDGE_ESPIONAGE_BASE_CHANCE      = 50,	// % at equal level
        BRIDGE_ESPIONAGE_CHANCE_PER_LEVEL = 15,	// % added per level of searcher edge
        BRIDGE_ESPIONAGE_MIN_CHANCE       = 5,	// a sweep is never impossible
        BRIDGE_ESPIONAGE_MAX_CHANCE       = 95,	// ...and never certain
        BRIDGE_ESPIONAGE_MAX_SPIES        = 64,	// fixed table, bounded
        BRIDGE_ESPIONAGE_MAX_PLAYERS      = 16,
        BRIDGE_ESPIONAGE_MISSION_LEN      = 24
    };

    struct BridgeSpyRecord
    {
        Bool     active;
        Int      owner;                  // player index that owns the spy
        ObjectID id;                     // live object id, validated on read
        Int      level;                  // 1..5 stealth level
        char     mission[BRIDGE_ESPIONAGE_MISSION_LEN];
        Bool     hasArea;
        Real     areaX;
        Real     areaY;
    };

    BridgeSpyRecord s_bridgeSpies[BRIDGE_ESPIONAGE_MAX_SPIES];
    int             s_bridgeCounterintel[BRIDGE_ESPIONAGE_MAX_PLAYERS];	// 0 = unset
    unsigned int    s_espionageFrame = BRIDGE_NO_FRAME;

    // A stealthed object that no detector has revealed is logically invisible
    // to a non-allied viewer -- the engine's own rule (Object.cpp:1754-1771).
    // /state and /events consult this so an undetected spy never leaks through
    // the bridge's bookkeeping. Disguisers stay visible, exactly as the engine
    // keeps them (KINDOF_DISGUISER short-circuit, Object.cpp:1761).
    Bool hiddenFromObserver(Object *obj, int observed)
    {
        if (obj == nullptr)
            return FALSE;
        if (!obj->testStatus(OBJECT_STATUS_STEALTHED) || obj->testStatus(OBJECT_STATUS_DETECTED))
            return FALSE;
        if (obj->isKindOf(KINDOF_DISGUISER))
            return FALSE;
        if (ThePlayerList == nullptr)
            return FALSE;
        Player *viewer = ThePlayerList->getNthPlayer(observed);
        if (viewer == nullptr || !viewer->isPlayerActive())
            return FALSE;
        return (viewer->getRelationship(obj->getTeam()) != ALLIES) ? TRUE : FALSE;
    }

    // Chance (in percent) that a sweep of power P finds a spy of level L.
    // 50% at parity; +/- 15 points per level of edge; clamped to 5..95 so it is
    // never certain and never zero. Curve: gap -4..+4 => 5,5,20,35,50,65,80,95,95
    // (the -4 and +4 rows clamp from -10 and 110).
    int espionageChancePct(int powerLevel, int spyLevel)
    {
        int gap = powerLevel - spyLevel;
        int chance = BRIDGE_ESPIONAGE_BASE_CHANCE + gap * BRIDGE_ESPIONAGE_CHANCE_PER_LEVEL;
        if (chance < BRIDGE_ESPIONAGE_MIN_CHANCE)
            chance = BRIDGE_ESPIONAGE_MIN_CHANCE;
        if (chance > BRIDGE_ESPIONAGE_MAX_CHANCE)
            chance = BRIDGE_ESPIONAGE_MAX_CHANCE;
        return chance;
    }

    // Deterministic 32-bit mix (FNV-1a style). Same inputs -> same output, so a
    // sweep run twice on the same tick, player, spy, power and level agrees with
    // itself -- this is what makes the tool testable without an engine RNG.
    unsigned int espionageHash(unsigned int a, unsigned int b, unsigned int c, unsigned int d)
    {
        unsigned int h = 2166136261u;
        h = (h ^ a) * 16777619u;
        h = (h ^ b) * 16777619u;
        h = (h ^ c) * 16777619u;
        h = (h ^ d) * 16777619u;
        h ^= (h >> 13);
        h *= 16777619u;
        h ^= (h >> 11);
        return h;
    }

    // Copy a query value keeping only [A-Za-z0-9_-]; every other byte becomes
    // '_' so a mission string can never break out of its JSON string.
    void sanitizeToken(const char *query, int queryLength, const char *key, char *dst, int dstSize)
    {
        if (dst == nullptr || dstSize <= 0)
            return;
        dst[0] = 0;
        char raw[64];
        if (!queryGetValue(query, queryLength, key, raw, sizeof(raw)))
            return;
        int i;
        for (i = 0; raw[i] != 0 && i < dstSize - 1; ++i)
        {
            char c = raw[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-')
                dst[i] = c;
            else
                dst[i] = '_';
        }
        dst[i] = 0;
    }

    // Clear the espionage tables when a match reloads (the logic frame went
    // backwards). Stale records would otherwise point at object ids that now
    // belong to a different match.
    void espionageResetIfNeeded(unsigned int frame)
    {
        if (s_espionageFrame != BRIDGE_NO_FRAME && frame < s_espionageFrame)
        {
            int i;
            for (i = 0; i < BRIDGE_ESPIONAGE_MAX_SPIES; ++i)
                s_bridgeSpies[i].active = FALSE;
            for (i = 0; i < BRIDGE_ESPIONAGE_MAX_PLAYERS; ++i)
                s_bridgeCounterintel[i] = 0;
        }
        s_espionageFrame = frame;
    }

    // Reuse the slot already holding this id, else take the first free slot.
    // Returns -1 when the table is full (bounded by design).
    int espionageFindOrAllocSpy(ObjectID id)
    {
        int i;
        int freeSlot = -1;
        for (i = 0; i < BRIDGE_ESPIONAGE_MAX_SPIES; ++i)
        {
            if (s_bridgeSpies[i].active && s_bridgeSpies[i].id == id)
                return i;
            if (!s_bridgeSpies[i].active && freeSlot < 0)
                freeSlot = i;
        }
        return freeSlot;
    }

    // The effective counter-intelligence level for a player (1 when unset).
    int espionageCounterintelLevel(int playerIndex)
    {
        if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS &&
            s_bridgeCounterintel[playerIndex] >= BRIDGE_ESPIONAGE_MIN_LEVEL)
            return s_bridgeCounterintel[playerIndex];
        return BRIDGE_ESPIONAGE_MIN_LEVEL;
    }

    // ---- "ever seen clear" ledger ------------------------------------------
    // The engine's per-object fog status cannot be trusted on its own:
    // OBJECTSHROUD_FOGGED means "seen before, not visible now", but the engine's
    // own per-player "ever seen" flag is not publicly readable, so a fresh match
    // wrongly reports hundreds of map objects (trees, SupplyDocks, castles, ...)
    // as FOGGED even though the observed player never actually saw them -- a
    // fog-of-war cheat. The bridge therefore keeps its own record of the
    // (playerIndex, ObjectID) pairs it has itself observed as OBJECTSHROUD_CLEAR
    // while serving /state for that player. An object may be reported as "fogged"
    // only when that exact pair is in this ledger; otherwise it is not reported
    // at all.
    //
    // Storage: a fixed open-addressing table (linear probe) plus a FIFO ring of
    // the same keys. It is bounded (BRIDGE_SEEN_CAPACITY pairs), never allocates
    // after the first clear, and a lookup is a short probe. The key carries the
    // player index, so each player keeps its own memory and switching the
    // observed player cannot corrupt it. The ledger is cleared only when the
    // match changes, detected by the logic frame going backwards (a reload
    // restarts the frame counter and reuses object ids, making old pairs stale).
    enum { BRIDGE_SEEN_SLOTS = 16384, BRIDGE_SEEN_CAPACITY = 8192 };
    const int BRIDGE_SEEN_EMPTY = -1;

    struct SeenKey
    {
        int player;		// player index, or BRIDGE_SEEN_EMPTY when the slot is free
        int id;			// ObjectID
    };

    SeenKey s_seenTable[BRIDGE_SEEN_SLOTS];		// open-addressing hash of live pairs
    SeenKey s_seenOrder[BRIDGE_SEEN_CAPACITY];	// FIFO ring, oldest evicted first
    int     s_seenOrderCount = 0;
    int     s_seenOrderWrite = 0;
    Bool    s_seenReady = FALSE;
    unsigned int s_seenFrame = BRIDGE_NO_FRAME;

    // Mix (player, id) into a slot index. Only needs a decent avalanche so that
    // nearby object ids do not land in the same slot.
    unsigned int seenHash(int player, int id)
    {
        unsigned int h = ((unsigned int)player + 1u) * 0x9E3779B1u;
        h ^= ((unsigned int)id + 1u) * 0x85EBCA6Bu;
        h ^= h >> 15;
        return h;
    }

    // Drop every remembered pair. Called on init and when the match changes.
    void seenLedgerClear()
    {
        int i;
        for (i = 0; i < BRIDGE_SEEN_SLOTS; ++i)
            s_seenTable[i].player = BRIDGE_SEEN_EMPTY;
        s_seenOrderCount = 0;
        s_seenOrderWrite = 0;
        s_seenFrame = BRIDGE_NO_FRAME;
        s_seenReady = TRUE;
    }

    // Remove one pair from the table with backward-shift deletion, so no
    // tombstone is ever left behind to break a later probe chain.
    void seenLedgerErase(int player, int id)
    {
        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                break;
            slot = (slot + 1) & mask;
        }
        if (s_seenTable[slot].player == BRIDGE_SEEN_EMPTY)
            return;			// not present (should not happen)

        unsigned int hole = slot;
        unsigned int scan = slot;
        for (;;)
        {
            scan = (scan + 1) & mask;
            if (s_seenTable[scan].player == BRIDGE_SEEN_EMPTY)
                break;

            unsigned int home = seenHash(s_seenTable[scan].player, s_seenTable[scan].id) & mask;
            Bool moveBack;
            if (hole <= scan)
                moveBack = (home <= hole || home > scan);
            else
                moveBack = (home <= hole && home > scan);

            if (moveBack)
            {
                s_seenTable[hole] = s_seenTable[scan];
                s_seenTable[scan].player = BRIDGE_SEEN_EMPTY;
                hole = scan;
            }
        }
    }

    // Remember (player, id). A no-op when it is already remembered.
    void seenLedgerAdd(int player, int id)
    {
        if (!s_seenReady)
            seenLedgerClear();

        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                return;			// already remembered
            slot = (slot + 1) & mask;
        }

        // Bound the ledger: before adding a brand-new pair, evict the oldest one.
        if (s_seenOrderCount >= BRIDGE_SEEN_CAPACITY)
        {
            seenLedgerErase(s_seenOrder[s_seenOrderWrite].player, s_seenOrder[s_seenOrderWrite].id);
            slot = seenHash(player, id) & mask;		// the erase may have moved the free slot
            while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
                slot = (slot + 1) & mask;
        }
        else
        {
            ++s_seenOrderCount;
        }

        s_seenTable[slot].player = player;
        s_seenTable[slot].id = id;

        s_seenOrder[s_seenOrderWrite].player = player;
        s_seenOrder[s_seenOrderWrite].id = id;
        s_seenOrderWrite = (s_seenOrderWrite + 1) % BRIDGE_SEEN_CAPACITY;
    }

    // TRUE when the bridge has itself seen this exact pair appear CLEAR.
    Bool seenLedgerHas(int player, int id)
    {
        if (!s_seenReady)
            seenLedgerClear();

        const unsigned int mask = (unsigned int)BRIDGE_SEEN_SLOTS - 1u;
        unsigned int slot = seenHash(player, id) & mask;
        while (s_seenTable[slot].player != BRIDGE_SEEN_EMPTY)
        {
            if (s_seenTable[slot].player == player && s_seenTable[slot].id == id)
                return TRUE;
            slot = (slot + 1) & mask;
        }
        return FALSE;
    }

    // ========================================================================
    // AI CONTROL -- silence / restore a player's built-in skirmish AI
    // ========================================================================
    // The engine creates one AIPlayer per computer-controlled player and keeps
    // it in Player::m_ai, built only by Player::setPlayerType (Player.cpp:738-755)
    // and torn down by Player::deletePlayerAI (Player.cpp:773-777). m_ai is
    // private with no public accessor, so presence is inferred honestly: a
    // skirmish AI is definitely present when isSkirmishAIPlayer() is true;
    // otherwise a PLAYER_COMPUTER still owns the engine's AI unless the bridge
    // itself removed it. These tables are reset when a match reloads (the logic
    // frame runs backwards), exactly like the espionage tables, so a stale
    // "removed" record never outlives its match.
    int     s_bridgeAiRemoved[BRIDGE_ESPIONAGE_MAX_PLAYERS];	// 1 = bridge deleted this player's AI
    int     s_bridgeAiWasSkirmish[BRIDGE_ESPIONAGE_MAX_PLAYERS];	// kind captured at removal (0/1)
    Bool    s_bridgeAiKnown[BRIDGE_ESPIONAGE_MAX_PLAYERS];		// TRUE once wasSkirmish was recorded
    unsigned int s_bridgeAiFrame = BRIDGE_NO_FRAME;

    void bridgeAiResetIfNeeded(unsigned int frame)
    {
        if (s_bridgeAiFrame != BRIDGE_NO_FRAME && frame < s_bridgeAiFrame)
        {
            int i;
            for (i = 0; i < BRIDGE_ESPIONAGE_MAX_PLAYERS; ++i)
            {
                s_bridgeAiRemoved[i] = 0;
                s_bridgeAiWasSkirmish[i] = 0;
                s_bridgeAiKnown[i] = FALSE;
            }
        }
        s_bridgeAiFrame = frame;
    }

    // TRUE when the player still owns a live engine AIPlayer. A skirmish AI is a
    // definitive yes; a computer player the bridge has not silenced is assumed
    // to still carry the engine's default AI (it is created along with the
    // player by setPlayerType). A human player never has one.
    Bool playerHasAI(Player *p, int playerIndex)
    {
        if (p == nullptr)
            return FALSE;
        if (p->isSkirmishAIPlayer())
            return TRUE;
        if (p->getPlayerType() != PLAYER_COMPUTER)
            return FALSE;
        if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS &&
            s_bridgeAiRemoved[playerIndex])
            return FALSE;
        return TRUE;
    }
}

BridgeServer::BridgeServer()
    : m_initialized(false),
      m_listenSocket(INVALID_SOCKET),
      m_stateCacheLength(0),
      m_lastCacheFrame(0),
      m_cacheValid(false),
      m_observedPlayer(0),
      m_eventCount(0),
      m_eventWrite(0),
      m_nextEventSeq(1)
{
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        m_clients[i].socket = INVALID_SOCKET;
        m_clients[i].length = 0;
        m_clients[i].buffer[0] = 0;
    }

    m_stateCache[0] = 0;
    m_eventsBuffer[0] = 0;
    m_orderBuffer[0] = 0;
    memset(m_events, 0, sizeof(m_events));
}

BridgeServer::~BridgeServer()
{
    shutdown();
}

void BridgeServer::createBridgeServer()
{
    if (TheBridgeServer == nullptr)
        TheBridgeServer = new BridgeServer();
}

void BridgeServer::init()
{
    if (m_initialized)
        return;

    // Request Winsock 2.2. Every failure path below is quiet and non-fatal:
    // the game keeps running with the bridge disabled rather than hanging.
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
        return;

    SOCKET listenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket == INVALID_SOCKET)
    {
        WSACleanup();
        return;
    }

    sockaddr_in address;
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);	// 127.0.0.1 only
    address.sin_port = htons(BRIDGE_PORT);

    // No SO_REUSEADDR: a second game instance should fail to bind rather than
    // silently steal the port from the first one.
    if (bind(listenSocket, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    if (listen(listenSocket, SOMAXCONN) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    // Non-blocking listener: accept() returns WSAEWOULDBLOCK when idle instead
    // of waiting for a client.
    u_long nonBlocking = 1;
    if (ioctlsocket(listenSocket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(listenSocket);
        WSACleanup();
        return;
    }

    m_listenSocket = listenSocket;
    m_initialized = true;

    // A fresh start (first run, or a match reload): drop the cached body and any
    // event history so nothing from the previous match is reported.
    m_stateCacheLength = 0;
    m_cacheValid = false;
    m_lastCacheFrame = 0;
    m_eventCount = 0;
    m_eventWrite = 0;
    m_nextEventSeq = 1;
    s_prevSnapshot.clear();
    s_prevFrame = BRIDGE_NO_FRAME;
    seenLedgerClear();
}

void BridgeServer::update()
{
    if (!m_initialized)
        return;

    // Rebuild the cached state (and record events) on a fixed cadence, not every
    // frame, so the bridge costs almost nothing on the frames in between.
    if (TheGameLogic != nullptr)
    {
        unsigned int frame = TheGameLogic->getFrame();
        if (!m_cacheValid ||
            frame < m_lastCacheFrame ||
            (frame - m_lastCacheFrame) >= (unsigned int)BRIDGE_CACHE_INTERVAL)
        {
            refreshCache();
            m_lastCacheFrame = frame;
        }
    }

    // Ask the OS which sockets are ready right now. The timeout is zero, so
    // this call never waits -- the game frame must not block here.
    fd_set readSet;
    FD_ZERO(&readSet);
    FD_SET(m_listenSocket, &readSet);

    // Hoisted loop counter: the older compilers this project builds with leak
    // a for-loop's int into the enclosing scope, so two loops in one function
    // must not both declare it.
    int i;
    for (i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        if (m_clients[i].socket != INVALID_SOCKET)
            FD_SET(m_clients[i].socket, &readSet);
    }

    timeval timeout;
    timeout.tv_sec = 0;
    timeout.tv_usec = 0;

    // The first argument is ignored on Windows; select() only inspects the sets.
    int ready = select(0, &readSet, nullptr, nullptr, &timeout);
    if (ready == SOCKET_ERROR || ready <= 0)
        return;

    if (FD_ISSET(m_listenSocket, &readSet))
        acceptClients();

    for (i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        SOCKET socket = m_clients[i].socket;
        if (socket != INVALID_SOCKET && FD_ISSET(socket, &readSet))
            readClient(i);
    }
}

void BridgeServer::acceptClients()
{
    // Accept at most one new client per frame; the listen backlog holds the
    // rest until later frames.
    sockaddr_in address;
    int addressLength = sizeof(address);
    SOCKET clientSocket = accept(m_listenSocket, reinterpret_cast<sockaddr *>(&address), &addressLength);
    if (clientSocket == INVALID_SOCKET)
        return;

    int slot = -1;
    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
    {
        if (m_clients[i].socket == INVALID_SOCKET)
        {
            slot = i;
            break;
        }
    }

    if (slot < 0)
    {
        // All slots busy -- drop the newcomer rather than queue more work.
        closesocket(clientSocket);
        return;
    }

    u_long nonBlocking = 1;
    if (ioctlsocket(clientSocket, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(clientSocket);
        return;
    }

    // A large send buffer lets a multi-hundred-kilobyte /state body be handed to
    // the kernel in a single send(), so a big reply never stalls a frame.
    int sendBuffer = BRIDGE_SEND_BUFFER;
    setsockopt(clientSocket, SOL_SOCKET, SO_SNDBUF, (const char *)&sendBuffer, sizeof(sendBuffer));

    m_clients[slot].socket = clientSocket;
    m_clients[slot].length = 0;
    m_clients[slot].buffer[0] = 0;
}

void BridgeServer::readClient(int index)
{
    Client &client = m_clients[index];

    int space = BRIDGE_REQUEST_LIMIT - client.length;
    if (space <= 0)
    {
        // The request is already longer than we will accept.
        closeClient(index);
        return;
    }

    char chunk[BRIDGE_READ_CHUNK];
    int received = recv(client.socket, chunk, sizeof(chunk), 0);

    if (received == 0)
    {
        closeClient(index);	// peer closed the connection
        return;
    }

    if (received == SOCKET_ERROR)
    {
        int error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK)
            return;			// no more data available right now
        closeClient(index);
        return;
    }

    int toCopy = (received < space) ? received : space;
    memcpy(client.buffer + client.length, chunk, toCopy);
    client.length += toCopy;
    client.buffer[client.length] = 0;

    // A request is complete once we see the blank line that ends the headers.
    if (strstr(client.buffer, "\r\n\r\n") != nullptr)
    {
        respond(index);
        closeClient(index);
    }
}

// Break the query off a request line that begins with `prefix` (the exact path,
// e.g. "GET /state"), returning its length. Returns -1 when the request is for
// a different path.
static int extractQuery(const char *buffer, const char *prefix, int prefixLength, const char **outQuery)
{
    if (strncmp(buffer, prefix, prefixLength) != 0)
        return -1;

    char after = buffer[prefixLength];
    if (after != ' ' && after != '?' && after != 0)
        return -1;

    const char *query = buffer + prefixLength;
    int length = 0;
    if (*query == '?')
    {
        ++query;			// skip the '?'
        while (query[length] != 0 && query[length] != ' ' &&
               query[length] != '\r' && query[length] != '\n')
            ++length;
    }

    *outQuery = query;
    return length;
}

void BridgeServer::respond(int index)
{
    Client &client = m_clients[index];

    const char *query = nullptr;
    int queryLength = extractQuery(client.buffer, "GET /state", 10, &query);

    if (queryLength >= 0)
    {
        // An optional ?player=N switches the observed player (whose fog both
        // /state and /events respect) and rebuilds the cache immediately.
        if (ThePlayerList != nullptr && query != nullptr)
        {
            char value[BRIDGE_ORDER_VALUE];
            long playerRaw = 0;
            if (queryGetValue(query, queryLength, "player", value, sizeof(value)) &&
                parseLongValue(value, playerRaw) &&
                playerRaw >= 0 && playerRaw < (long)ThePlayerList->getPlayerCount())
            {
                setObservedPlayer((int)playerRaw);
            }
        }

        if (!m_cacheValid)
            refreshCache();

        sendResponse(client.socket, "200 OK", m_stateCache, m_stateCacheLength);
        return;
    }

    queryLength = extractQuery(client.buffer, "GET /events", 11, &query);
    if (queryLength >= 0)
    {
        buildEventsJson(query, queryLength, m_eventsBuffer, sizeof(m_eventsBuffer));
        sendResponse(client.socket, "200 OK", m_eventsBuffer, (int)strlen(m_eventsBuffer));
        return;
    }

    queryLength = extractQuery(client.buffer, "GET /order", 10, &query);
    if (queryLength >= 0)
    {
        // A k=scan reply can be large, so the body is assembled in a member
        // buffer rather than on the stack.
        m_orderBuffer[0] = 0;
        handleOrder(query, queryLength, m_orderBuffer, (int)sizeof(m_orderBuffer));
        sendResponse(client.socket, "200 OK", m_orderBuffer, (int)strlen(m_orderBuffer));
        return;
    }

    const char *notFound = "{\"error\":\"not found\"}";
    sendResponse(client.socket, "404 Not Found", notFound, (int)strlen(notFound));
}

void BridgeServer::closeClient(int index)
{
    Client &client = m_clients[index];
    if (client.socket != INVALID_SOCKET)
    {
        closesocket(client.socket);
        client.socket = INVALID_SOCKET;
    }
    client.length = 0;
}

void BridgeServer::sendAll(SOCKET socket, const char *data, int length)
{
    // Bounded non-blocking writes. A small loopback response normally fits the
    // socket buffer and completes on the first call; if a send would block we
    // retry a couple of times and then give up rather than stall a frame.
    int sent = 0;
    int blockedAttempts = 0;
    while (sent < length && blockedAttempts < 3)
    {
        int result = send(socket, data + sent, length - sent, 0);
        if (result == SOCKET_ERROR)
        {
            if (WSAGetLastError() == WSAEWOULDBLOCK)
            {
                ++blockedAttempts;
                continue;
            }
            return;
        }
        sent += result;
    }
}

// Send a complete HTTP/1.1 response: headers, then the body as a second write.
// Splitting the two avoids a second large buffer just to concatenate them.
void BridgeServer::sendResponse(SOCKET socket, const char *status, const char *body, int bodyLength)
{
    if (body == nullptr || bodyLength < 0)
        bodyLength = 0;

    char header[256];
    int written = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, bodyLength);

    if (written < 0)
        return;

    int headerLength = (written < (int)sizeof(header)) ? written : (int)sizeof(header) - 1;
    sendAll(socket, header, headerLength);

    if (bodyLength > 0)
        sendAll(socket, body, bodyLength);
}

void BridgeServer::setObservedPlayer(int playerIndex)
{
    if (playerIndex == m_observedPlayer)
        return;

    m_observedPlayer = playerIndex;

    // The snapshot was scoped to the old player's fog of war, so drop it: the
    // next refresh would otherwise report a burst of spurious created/destroyed
    // events for objects that only differ because the viewer changed.
    s_prevSnapshot.clear();
    s_prevFrame = BRIDGE_NO_FRAME;
    m_cacheValid = false;
    refreshCache();
}

void BridgeServer::refreshCache()
{
    buildStateJson(m_stateCache, sizeof(m_stateCache));
    m_stateCacheLength = (int)strlen(m_stateCache);
    m_cacheValid = true;

    // ---- advance the event snapshot (only meaningful while a match runs) ----
    if (TheGameLogic == nullptr || ThePlayerList == nullptr)
    {
        s_prevSnapshot.clear();
        s_prevFrame = BRIDGE_NO_FRAME;
        return;
    }

    Int playerCount = ThePlayerList->getPlayerCount();
    Int observed = m_observedPlayer;
    if (observed < 0 || observed >= playerCount)
        observed = 0;

    unsigned int frame = TheGameLogic->getFrame();

    // The very first sample of a match, or a frame that went backwards (a match
    // reload), primes the snapshot without emitting a created event for every
    // object already on the map.
    Bool firstSample = (s_prevFrame == BRIDGE_NO_FRAME);
    if (!firstSample && frame < s_prevFrame)
    {
        s_prevSnapshot.clear();
        firstSample = TRUE;
    }

    SnapshotMap current;

    Object *obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();

        Player *owner = obj->getControllingPlayer();
        Bool isOwn = (owner != nullptr && owner->getPlayerIndex() == observed);

        Bool known = isOwn;
        ObjectShroudStatus ss = OBJECTSHROUD_SHROUDED;
        if (!known)
        {
            ss = obj->getShroudedStatus(observed);
            // No cheating: only CLEAR or FOGGED objects are ever tracked.
            known = (ss == OBJECTSHROUD_CLEAR || ss == OBJECTSHROUD_FOGGED);
        }
        // ...and a stealthed spy no detector has revealed must not enter the
        // snapshot at all, or /events would leak its creation and position.
        if (known && hiddenFromObserver(obj, observed))
            known = FALSE;

        if (known)
        {
            PrevEntry entry;
            entry.hp = objectHealthRatio(obj);
            const Coord3D *pos = obj->getPosition();
            entry.x = (pos != nullptr) ? pos->x : 0.0f;
            entry.y = (pos != nullptr) ? pos->y : 0.0f;
            const ThingTemplate *tpl = obj->getTemplate();
            sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", entry.type, (int)sizeof(entry.type));

            // The real attacker is readable (BodyModule.h:170 / ActiveBody.h:89).
            // -1 only when the source id is zero (INVALID_ID) or the attacker is
            // no longer in the world; byType is filled only when it still is.
            entry.by = -1;
            entry.byType[0] = 0;
            BodyModuleInterface *body = obj->getBodyModule();
            if (body != nullptr)
            {
                const DamageInfo *damageInfo = body->getLastDamageInfo();
                if (damageInfo != nullptr && damageInfo->in.m_sourceID != INVALID_ID)
                {
                    entry.by = (int)damageInfo->in.m_sourceID;
                    Object *attacker = TheGameLogic->findObjectByID(damageInfo->in.m_sourceID);
                    if (attacker != nullptr)
                    {
                        const ThingTemplate *attackerTpl = attacker->getTemplate();
                        sanitizeName((attackerTpl != nullptr) ? attackerTpl->getName().str() : "",
                            entry.byType, (int)sizeof(entry.byType));
                    }
                }
            }

            current[(unsigned int)obj->getID()] = entry;
        }

        obj = next;
    }

    if (!firstSample)
    {
        SnapshotMap::iterator it;

        // created / damaged: walk the new snapshot and compare with the old one.
        for (it = current.begin(); it != current.end(); ++it)
        {
            SnapshotMap::iterator prev = s_prevSnapshot.find(it->first);
            if (prev == s_prevSnapshot.end())
            {
                pushEvent(BRIDGE_EVENT_CREATED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type,
                    it->second.by, it->second.byType, frame);
            }
            else if (it->second.hp < prev->second.hp)
            {
                pushEvent(BRIDGE_EVENT_DAMAGED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type,
                    it->second.by, it->second.byType, frame);
            }
        }

        // destroyed: anything in the old snapshot that is gone now.
        for (it = s_prevSnapshot.begin(); it != s_prevSnapshot.end(); ++it)
        {
            if (current.find(it->first) == current.end())
            {
                pushEvent(BRIDGE_EVENT_DESTROYED, (int)it->first,
                    it->second.x, it->second.y, it->second.hp, it->second.type,
                    it->second.by, it->second.byType, frame);
            }
        }
    }

    s_prevSnapshot.swap(current);
    s_prevFrame = frame;
}

void BridgeServer::pushEvent(int kind, int id, float x, float y, float hp, const char *type, int by, const char *byType, unsigned int tick)
{
    BridgeEvent &event = m_events[m_eventWrite];

    event.seq = m_nextEventSeq++;
    event.tick = tick;
    event.kind = kind;
    event.id = id;
    event.x = x;
    event.y = y;
    event.hp = hp;
    event.by = by;
    sanitizeName(type, event.type, (int)sizeof(event.type));
    sanitizeName(byType, event.byType, (int)sizeof(event.byType));

    m_eventWrite = (m_eventWrite + 1) % BRIDGE_EVENT_CAPACITY;
    if (m_eventCount < BRIDGE_EVENT_CAPACITY)
        ++m_eventCount;
}

// The engine has no "population" concept, so this is honestly derived from the
// objects the player actually owns, and every rule is stated in the comment on
// its counter below. It walks the live object list once, allocates nothing and
// is bounded by the object count. It is the single source of truth shared by the
// k=pops order and the additive /state "pops" key, so the two can never drift.
void BridgeServer::computePops(Player *player, BridgePops &out)
{
    out.workers = 0;
    out.houses = 0;
    out.civilians = 0;
    out.housing = 0;
    out.idle = 0;
    out.buildings = 0;
    out.units = 0;

    if (player == nullptr || TheGameLogic == nullptr)
        return;

    const Int playerIndex = player->getPlayerIndex();
    Object *obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();
        Player *owner = obj->getControllingPlayer();

        if (owner != nullptr && owner->getPlayerIndex() == playerIndex)
        {
            const ThingTemplate *tpl = obj->getTemplate();
            const Bool isStructure = obj->isKindOf(KINDOF_STRUCTURE);

            // Plain owned counts: a structure is a building; any other owned
            // object that is not a transient projectile is a unit.
            if (isStructure)
                ++out.buildings;
            else if (!obj->isKindOf(KINDOF_PROJECTILE))
                ++out.units;

            // workers: the engine's own "is this a dozer" test is
            // isKindOf(KINDOF_DOZER) (BuildAssistant.cpp:88-101). The GLA Worker
            // carries the same flag, which is why dozer and worker share it.
            if (obj->isKindOf(KINDOF_DOZER))
                ++out.workers;

            // houses: an owned structure that is NOT in this faction's own build
            // list. Player::canBuild (Player.cpp:2943) is the engine's per-player
            // "could I build this" test, so a template it rejects is not part of
            // the faction's list -- a captured, civilian or neutral structure.
            // NOTE: canBuild also fails on unmet prerequisites or a maxed cap, so
            // a player's OWN producer at its cap can be counted here; that limit
            // is documented in notes/plan-economy-report.md.
            if (isStructure && tpl != nullptr && !player->canBuild(tpl))
                ++out.houses;

            // civilians: owned infantry with no weapon, guarded by the engine's
            // own tests so a worker (infantry + dozer) or a fighting infantry is
            // never counted -- not KINDOF_CAN_ATTACK (Object.cpp:3383),
            // !hasAnyWeapon() (Object.h:480), and not a dozer.
            if (obj->isKindOf(KINDOF_INFANTRY) &&
                !obj->isKindOf(KINDOF_CAN_ATTACK) &&
                !obj->isKindOf(KINDOF_DOZER) &&
                !obj->hasAnyWeapon())
                ++out.civilians;

            // idle: an owned, non-structure unit whose AI state the /state
            // activity logic already buckets as "idle" (activityCategory above).
            if (!isStructure)
            {
                AIUpdateInterface *ai = obj->getAI();
                if (ai != nullptr)
                {
                    const char *category = activityCategory(ai->getAIStateType());
                    if (category != nullptr && strcmp(category, "idle") == 0)
                        ++out.idle;
                }
            }
        }

        obj = next;
    }

    // Derived capacity: OUR model, not engine truth -- one house * K slots.
    out.housing = out.houses * BRIDGE_HOUSING_PER_HOUSE;
}

void BridgeServer::buildStateJson(char *out, int outSize)
{
    if (out == nullptr || outSize <= 0)
        return;

    // Before a match is loaded the game singletons may be null.
    if (ThePlayerList == nullptr || TheGameLogic == nullptr)
    {
        snprintf(out, outSize, "{\"ready\":false}");
        return;
    }

    // The seen-ledger maps a (player, id) pair to "this bridge saw it clear". The
    // frame counter restarts and object ids are reused on a match reload, so a
    // frame that ran backwards means every remembered pair is now stale.
    unsigned int matchFrame = TheGameLogic->getFrame();
    if (!s_seenReady)
        seenLedgerClear();
    else if (s_seenFrame != BRIDGE_NO_FRAME && matchFrame < s_seenFrame)
        seenLedgerClear();
    s_seenFrame = matchFrame;

    Int playerCount = ThePlayerList->getPlayerCount();
    Int observed = m_observedPlayer;
    if (observed < 0 || observed >= playerCount)
        observed = 0;

    int length = 0;
    appendFormat(out, outSize, length,
        "{\"ready\":true,\"tick\":%u,\"paused\":%s,\"objects\":%u,\"players\":[",
        (unsigned int)TheGameLogic->getFrame(),
        TheGameLogic->isGamePaused() ? "true" : "false",
        (unsigned int)TheGameLogic->getObjectCount());

    // The players array keeps the shape it always had (i + money) and gains
    // name/side/general, so an operator can tell which in-game player a row
    // belongs to. The engine keeps these as UnicodeString; the bridge speaks
    // ASCII, so anything outside it is replaced rather than dropped.
    Int i;
    for (i = 0; i < playerCount; ++i)
    {
        Player *player = ThePlayerList->getNthPlayer(i);
        UnsignedInt money = 0;
        if (player != nullptr && player->getMoney() != nullptr)
            money = player->getMoney()->countMoney();

        char nameBuf[64] = "";
        char generalBuf[64] = "";
        char sideBuf[32] = "";
        if (player != nullptr)
        {
            narrowAscii(player->getPlayerDisplayName(), nameBuf, sizeof(nameBuf));
            narrowAscii(player->getGeneralName(), generalBuf, sizeof(generalBuf));
            narrowAscii(player->getSide(), sideBuf, sizeof(sideBuf));
        }

        appendFormat(out, outSize, length,
            "%s{\"i\":%d,\"money\":%u,\"name\":\"%s\",\"general\":\"%s\",\"side\":\"%s\"}",
            (i > 0) ? "," : "", (int)i, (unsigned int)money,
            nameBuf, generalBuf, sideBuf);
    }

    appendFormat(out, outSize, length, "]");

    // ---- playable map extent, so a caller can clamp /order destinations ----
    // getExtent() reports the playable region in world units (lo .. hi). The
    // non-playable border strip lives only in the W3D device height map and has
    // no cheap logic-side getter, so it is deliberately not reported rather than
    // guessed. The key is emitted only when the terrain logic exists.
    if (TheTerrainLogic != nullptr)
    {
        Region3D region;
        region.lo.x = region.lo.y = region.lo.z = 0.0f;
        region.hi.x = region.hi.y = region.hi.z = 0.0f;
        TheTerrainLogic->getExtent(&region);

        appendFormat(out, outSize, length,
            ",\"map\":{\"minX\":%.2f,\"minY\":%.2f,\"maxX\":%.2f,\"maxY\":%.2f}",
            (double)region.lo.x, (double)region.lo.y, (double)region.hi.x, (double)region.hi.y);
    }

    // ---- the observed player, with money and power ----
    Player *viewer = (playerCount > 0) ? ThePlayerList->getNthPlayer(observed) : nullptr;
    unsigned int viewerMoney = 0;
    int produced = 0;
    int consumed = 0;
    if (viewer != nullptr)
    {
        if (viewer->getMoney() != nullptr)
            viewerMoney = viewer->getMoney()->countMoney();
        if (viewer->getEnergy() != nullptr)
        {
            produced = viewer->getEnergy()->getProduction();
            consumed = viewer->getEnergy()->getConsumption();
        }
    }

    appendFormat(out, outSize, length,
        ",\"player\":{\"index\":%d,\"money\":%u,\"power\":{\"produced\":%d,\"consumed\":%d}}",
        (int)observed, viewerMoney, produced, consumed);

    // ---- the observed player's war-state (additive "war" key) ----
    // Income, unit count, rank / promotion points and completed upgrades, all
    // read straight from the engine. A value the engine does not expose is the
    // string "unavailable", never a guessed number.
    Bool live = (TheGameLogic->isInGame() && !TheGameLogic->isInShellGame());
    if (viewer != nullptr && live)
    {
        // Money::getCashPerMinute() (Money.h:84): rolling income over the last
        // 60 logic seconds, tracked by Money::deposit (Money.cpp:120).
        unsigned int income = 0;
        if (viewer->getMoney() != nullptr)
            income = viewer->getMoney()->getCashPerMinute();

        // The engine has no per-player unit cap (no such member on Player or
        // GlobalData), so the cap is "unavailable". The count uses the engine's
        // own observer definition: score objects that are not structures
        // (ControlBarObserver.cpp:349-352).
        KindOfMaskType unitSet;
        KindOfMaskType unitClear;
        unitSet.set(KINDOF_SCORE);
        unitClear.set(KINDOF_STRUCTURE);
        int unitCount = viewer->countObjects(unitSet, unitClear);

        appendFormat(out, outSize, length,
            ",\"war\":{\"income\":%u,\"incomeUnit\":\"cash_per_minute\",\"unitCap\":\"unavailable\",\"unitCount\":%d,\"rank\":%d,\"points\":%d,\"sci\":%d,\"upgrades\":[",
            (unsigned int)income, unitCount,
            (int)viewer->getRankLevel(), (int)viewer->getSkillPoints(),
            (int)viewer->getSciencePurchasePoints());

        // Completed player-level upgrades: walk the upgrade catalogue and keep
        // the ones Player::hasUpgradeComplete already satisfies (Player.h:313).
        int upEmitted = 0;
        if (TheUpgradeCenter != nullptr)
        {
            UpgradeTemplate *upg = TheUpgradeCenter->firstUpgradeTemplate();
            while (upg != nullptr && upEmitted < BRIDGE_MAX_UPGRADES)
            {
                UpgradeTemplate *nextUpg = upg->friend_getNext();
                if (viewer->hasUpgradeComplete(upg))
                {
                    char upgradeName[48];
                    sanitizeName(upg->getUpgradeName().str(), upgradeName, (int)sizeof(upgradeName));
                    appendFormat(out, outSize, length, "%s\"%s\"", (upEmitted > 0) ? "," : "", upgradeName);
                    ++upEmitted;
                }
                upg = nextUpg;
            }
        }
        appendFormat(out, outSize, length, "]}");
    }

    // ---- population / housing (additive "pops" key) ----
    // The engine has no population concept; this is derived from the objects the
    // player actually owns -- the exact same computation k=pops returns, via the
    // shared computePops. It sits right after "war" so it reads as part of the
    // player/war block. It is a separate bounded object walk (the player/war keys
    // are emitted before the own/prod loops), which refreshes only every
    // BRIDGE_CACHE_INTERVAL frames, so it adds no per-frame cost.
    if (viewer != nullptr && live)
    {
        BridgePops pops;
        computePops(viewer, pops);
        appendFormat(out, outSize, length,
            ",\"pops\":{\"player\":%d,\"workers\":%d,\"houses\":%d,\"civilians\":%d,\"housing\":%d,\"idle\":%d,\"buildings\":%d,\"units\":%d}",
            (int)observed, pops.workers, pops.houses, pops.civilians, pops.housing,
            pops.idle, pops.buildings, pops.units);
    }

    // ---- production queues (additive "prod" key) ----
    // For each owned producer with a non-empty queue: its object id, then per
    // queue entry the template name, the remaining count, and percent complete
    // 0..100 (ProductionUpdate.h:72-87 ProductionEntry, ProductionUpdate.h:166).
    if (viewer != nullptr && live)
    {
        appendFormat(out, outSize, length, ",\"prod\":[");
        int prodEmitted = 0;
        Object *prodObj = TheGameLogic->getFirstObject();
        while (prodObj != nullptr && prodEmitted < BRIDGE_MAX_PRODUCERS)
        {
            Object *nextProd = prodObj->getNextObject();
            Player *prodOwner = prodObj->getControllingPlayer();
            if (prodOwner != nullptr && prodOwner->getPlayerIndex() == observed)
            {
                ProductionUpdateInterface *pu = prodObj->getProductionUpdateInterface();
                if (pu != nullptr && pu->getProductionCount() > 0)
                {
                    appendFormat(out, outSize, length, "%s{\"id\":%d,\"q\":[",
                        (prodEmitted > 0) ? "," : "", (int)prodObj->getID());

                    int qn = 0;
                    const ProductionEntry *entry = pu->firstProduction();
                    while (entry != nullptr && qn < BRIDGE_MAX_QUEUE_ITEMS)
                    {
                        const ProductionEntry *nextEntry = pu->nextProduction(entry);

                        char itemName[48];
                        if (entry->getProductionType() == PRODUCTION_UPGRADE)
                        {
                            const UpgradeTemplate *upgrade = entry->getProductionUpgrade();
                            sanitizeName((upgrade != nullptr) ? upgrade->getUpgradeName().str() : "",
                                itemName, (int)sizeof(itemName));
                        }
                        else
                        {
                            const ThingTemplate *item = entry->getProductionObject();
                            sanitizeName((item != nullptr) ? item->getName().str() : "",
                                itemName, (int)sizeof(itemName));
                        }

                        appendFormat(out, outSize, length,
                            "%s{\"tt\":\"%s\",\"n\":%d,\"pc\":%.1f}",
                            (qn > 0) ? "," : "", itemName,
                            (int)entry->getProductionQuantityRemaining(),
                            (double)entry->getPercentComplete());

                        ++qn;
                        entry = nextEntry;
                    }

                    appendFormat(out, outSize, length, "]}");
                    ++prodEmitted;
                }
            }
            prodObj = nextProd;
        }
        appendFormat(out, outSize, length, "]");
    }

    // ---- what the observed player may build right now (additive "buildable") ----
    // Every ThingTemplate the player's own prereq check accepts
    // (Player::canBuild, Player.h:267). This is player-level: it does not account
    // for a specific builder or a build spot; those stay with the canbuild /
    // bestspot /order kinds.
    if (viewer != nullptr && live && TheThingFactory != nullptr)
    {
        appendFormat(out, outSize, length, ",\"buildable\":[");
        int buildEmitted = 0;
        const ThingTemplate *btpl = TheThingFactory->firstTemplate();
        while (btpl != nullptr && buildEmitted < BRIDGE_MAX_BUILDABLE)
        {
            const ThingTemplate *nextBtpl = btpl->friend_getNextTemplate();
            if (viewer->canBuild(btpl))
            {
                char buildName[48];
                sanitizeName(btpl->getName().str(), buildName, (int)sizeof(buildName));
                appendFormat(out, outSize, length, "%s\"%s\"", (buildEmitted > 0) ? "," : "", buildName);
                ++buildEmitted;
            }
            btpl = nextBtpl;
        }
        appendFormat(out, outSize, length, "]");
        if (buildEmitted >= BRIDGE_MAX_BUILDABLE)
            appendFormat(out, outSize, length, ",\"buildableTruncated\":true");
    }

    // ---- own objects, then the enemy objects the viewer may know about ----
    // One shared budget bounds the total number of objects in the reply.
    int emitted = 0;

    appendFormat(out, outSize, length, ",\"own\":[");
    Object *obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();
        if (emitted >= BRIDGE_MAX_OBJECTS)
            break;

        Player *owner = obj->getControllingPlayer();
        if (owner != nullptr && owner->getPlayerIndex() == observed)
        {
            appendFormat(out, outSize, length, "%s", (emitted > 0) ? "," : "");
            appendObjectFragment(out, outSize, length, obj, FALSE, nullptr);
            ++emitted;
        }

        obj = next;
    }

    appendFormat(out, outSize, length, "],\"enemy_known\":[");
    int enemyEmitted = 0;
    obj = TheGameLogic->getFirstObject();
    while (obj != nullptr)
    {
        Object *next = obj->getNextObject();
        if (emitted >= BRIDGE_MAX_OBJECTS)
            break;

        Player *owner = obj->getControllingPlayer();
        Bool isOwn = (owner != nullptr && owner->getPlayerIndex() == observed);
        if (!isOwn)
        {
            // No cheating, stealth edition: a stealthed object that no detector
            // has revealed is logically invisible to this viewer even when its
            // cell is clear, so skip it before the shroud test can emit it as
            // "seen":"clear". This is the engine's own rule (Object.cpp:1754).
            if (hiddenFromObserver(obj, observed))
            {
                obj = next;
                continue;
            }

            ObjectShroudStatus ss = obj->getShroudedStatus(observed);

            // No cheating: SHROUDED is never emitted, and FOGGED is emitted only
            // when this bridge has itself seen that exact (player, id) pair clear
            // in this match. A FOGGED object the bridge never saw clear is the
            // engine's stale "seen before" memory talking, so it is dropped.
            const char *seen = nullptr;
            if (ss == OBJECTSHROUD_CLEAR)
            {
                seenLedgerAdd(observed, (int)obj->getID());
                seen = "clear";
            }
            else if (ss == OBJECTSHROUD_FOGGED && seenLedgerHas(observed, (int)obj->getID()))
            {
                seen = "fogged";
            }

            if (seen != nullptr)
            {
                appendFormat(out, outSize, length, "%s", (enemyEmitted > 0) ? "," : "");
                appendObjectFragment(out, outSize, length, obj, TRUE, seen);
                ++enemyEmitted;
                ++emitted;
            }
        }

        obj = next;
    }

    appendFormat(out, outSize, length, "]");

    if (emitted >= BRIDGE_MAX_OBJECTS)
        appendFormat(out, outSize, length, ",\"truncated\":true");

    appendFormat(out, outSize, length, "}");
}

void BridgeServer::buildEventsJson(const char *query, int queryLength, char *out, int outSize)
{
    if (out == nullptr || outSize <= 0)
        return;

    // ?since=N returns only events with a sequence greater than N. A missing or
    // malformed value means "everything still buffered".
    long sinceRaw = 0;
    char value[BRIDGE_ORDER_VALUE];
    if (queryGetValue(query, queryLength, "since", value, sizeof(value)))
        parseLongValue(value, sinceRaw);

    unsigned int newest = (m_nextEventSeq > 0) ? (m_nextEventSeq - 1) : 0;

    int length = 0;
    appendFormat(out, outSize, length,
        "{\"tick\":%u,\"seq\":%u,\"observed\":%d,\"events\":[",
        (TheGameLogic != nullptr) ? (unsigned int)TheGameLogic->getFrame() : 0u,
        newest, m_observedPlayer);

    // Walk the ring oldest -> newest and emit everything newer than `since`.
    int start = (m_eventWrite - m_eventCount + BRIDGE_EVENT_CAPACITY) % BRIDGE_EVENT_CAPACITY;
    int emitted = 0;
    int i;
    for (i = 0; i < m_eventCount; ++i)
    {
        BridgeEvent &event = m_events[(start + i) % BRIDGE_EVENT_CAPACITY];
        if ((long)event.seq <= sinceRaw)
            continue;

        const char *kindText = "damaged";
        if (event.kind == BRIDGE_EVENT_CREATED)
            kindText = "created";
        else if (event.kind == BRIDGE_EVENT_DESTROYED)
            kindText = "destroyed";

        appendFormat(out, outSize, length,
            "%s{\"seq\":%u,\"t\":%u,\"kind\":\"%s\",\"id\":%d,\"type\":\"%s\",\"x\":%.2f,\"y\":%.2f,\"hp\":%.2f,\"by\":%d",
            (emitted > 0) ? "," : "", event.seq, event.tick, kindText, event.id, event.type,
            (double)event.x, (double)event.y, (double)event.hp, event.by);

        // byType is present only when the attacker object was still findable.
        if (event.byType[0] != 0)
            appendFormat(out, outSize, length, ",\"byType\":\"%s\"", event.byType);

        appendFormat(out, outSize, length, "}");
        ++emitted;
    }

    appendFormat(out, outSize, length, "]}");
}

void BridgeServer::handleOrder(const char *query, int queryLength, char *out, int outSize)
{
    // Orders only make sense while a real match is running. In the shell (or
    // before a match loads) the logic has no selection to act on, so refuse
    // rather than silently no-op.
    if (TheGameLogic == nullptr || ThePlayerList == nullptr ||
        !TheGameLogic->isInGame() || TheGameLogic->isInShellGame())
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"no game\"}");
        return;
    }

    char value[BRIDGE_ORDER_VALUE];

    // ---- player index ----------------------------------------------------
    long playerRaw = 0;
    if (!queryGetValue(query, queryLength, "p", value, sizeof(value)) ||
        !parseLongValue(value, playerRaw) ||
        playerRaw < 0 || playerRaw >= (long)ThePlayerList->getPlayerCount())
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
        return;
    }

    const Int playerIndex = (Int)playerRaw;
    Player *player = ThePlayerList->getNthPlayer(playerIndex);
    if (player == nullptr)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
        return;
    }

    // ---- unit ids --------------------------------------------------------
    // The command messages carry no object list of their own: the logic applies
    // MSG_DO_MOVETO / MSG_DO_ATTACK_OBJECT to the issuing player's *current
    // selection*. So the requested ids are resolved here (live objects owned by
    // that player only) and become a leading MSG_CREATE_SELECTED_GROUP. The list
    // is left empty for the kinds that carry no unit list (spawn).
    char idsValue[BRIDGE_ORDER_VALUE];
    queryGetValue(query, queryLength, "ids", idsValue, sizeof(idsValue));

    ObjectID accepted[BRIDGE_MAX_ORDER_IDS];
    int acceptedCount = 0;
    const char *cursor = idsValue;
    while (*cursor != 0 && acceptedCount < BRIDGE_MAX_ORDER_IDS)
    {
        const char *comma = strchr(cursor, ',');
        int tokenLength = comma ? (int)(comma - cursor) : (int)strlen(cursor);

        if (tokenLength > 0)
        {
            char token[32];
            if (tokenLength >= (int)sizeof(token))
                tokenLength = (int)sizeof(token) - 1;
            memcpy(token, cursor, tokenLength);
            token[tokenLength] = 0;

            long idRaw = 0;
            if (parseLongValue(token, idRaw) && idRaw >= 0)
            {
                ObjectID id = (ObjectID)idRaw;
                Object *obj = TheGameLogic->findObjectByID(id);
                if (obj != nullptr && obj->getControllingPlayer() == player)
                    accepted[acceptedCount++] = id;
            }
        }

        if (comma == nullptr)
            break;
        cursor = comma + 1;
    }

    // ---- order kind ------------------------------------------------------
    char kindValue[BRIDGE_ORDER_VALUE];
    if (!queryGetValue(query, queryLength, "k", kindValue, sizeof(kindValue)))
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad order\"}");
        return;
    }

    // ---- AI control: silence / restore a player's built-in skirmish AI ----
    // These act on the player's owned AIPlayer directly (Player.cpp:738/773);
    // they carry no command list and no unit ids. The bridge records what it did
    // so a repeated request answers honestly instead of claiming a second
    // removal. The engine creates m_ai only for PLAYER_COMPUTER, so silencing it
    // does not touch teams, scripts, superweapons or base defence (none of those
    // live inside AIPlayer -- notes/ai-capabilities.md section 12).
    bridgeAiResetIfNeeded(TheGameLogic->getFrame());

    if (strcmp(kindValue, "noai") == 0)
    {
        if (playerHasAI(player, playerIndex))
        {
            // Capture the kind before deleting it, so k=ai can rebuild the same
            // one through setPlayerType (Player.cpp:745-753).
            if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS)
            {
                s_bridgeAiWasSkirmish[playerIndex] = player->isSkirmishAIPlayer() ? 1 : 0;
                s_bridgeAiKnown[playerIndex] = TRUE;
            }

            player->deletePlayerAI();	// deleteInstance(m_ai); m_ai = nullptr; -- Player.cpp:773-777
            if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS)
                s_bridgeAiRemoved[playerIndex] = 1;

            snprintf(out, outSize, "{\"ok\":true,\"player\":%d,\"ai\":\"removed\"}", playerIndex);
        }
        else
        {
            // Nothing to remove: a human player, or the bridge already silenced it.
            snprintf(out, outSize, "{\"ok\":true,\"player\":%d,\"ai\":\"none\"}", playerIndex);
        }
        return;
    }

    if (strcmp(kindValue, "ai") == 0)
    {
        // The optional difficulty is validated but the engine exposes no public
        // per-player setter for an existing AI: AIPlayer::setAIDifficulty is
        // public (AIPlayer.h:192) yet Player::m_ai is private with no public
        // accessor, and Player::setPlayerType takes no difficulty. So the AI is
        // rebuilt at the engine default -- TheScriptEngine's global difficulty
        // (AIPlayer.cpp:99 sets m_difficulty that way) -- and the reply says so
        // rather than pretending a requested level was applied.
        if (queryGetValue(query, queryLength, "difficulty", value, sizeof(value)))
        {
            if (value[0] != 0 &&
                strcmp(value, "easy") != 0 && strcmp(value, "normal") != 0 &&
                strcmp(value, "hard") != 0 && strcmp(value, "brutal") != 0)
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad difficulty\"}");
                return;
            }
        }

        if (playerHasAI(player, playerIndex))
        {
            // Already has an engine AI; leave it untouched (idempotent) and say so.
            snprintf(out, outSize,
                "{\"ok\":true,\"player\":%d,\"ai\":\"present\",\"difficulty\":\"engine-default\"}",
                playerIndex);
            return;
        }

        // Rebuild it. Use the recorded kind when the bridge removed it before;
        // otherwise (a human slot handed to the computer) default to a skirmish
        // AI, which is the kind skirmish matches use and which also skips
        // setPlayerType's TheAI dereference on its non-skirmish branch
        // (Player.cpp:747).
        Bool skirmish = TRUE;
        if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS &&
            s_bridgeAiKnown[playerIndex])
            skirmish = s_bridgeAiWasSkirmish[playerIndex] ? TRUE : FALSE;

        player->setPlayerType(PLAYER_COMPUTER, skirmish);

        if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS)
        {
            s_bridgeAiRemoved[playerIndex] = 0;
            s_bridgeAiWasSkirmish[playerIndex] = skirmish ? 1 : 0;
            s_bridgeAiKnown[playerIndex] = TRUE;
        }

        snprintf(out, outSize,
            "{\"ok\":true,\"player\":%d,\"ai\":\"created\",\"difficulty\":\"engine-default\"}",
            playerIndex);
        return;
    }

    // ---- direct-power endpoints (no command list) ------------------------
    // These act on the logic directly (single-player only, like every MSG_DO_*
    // path here) and reply from the logic, never from a stale cached value.

    if (strcmp(kindValue, "canbuild") == 0)
    {
        // Read-only: is this spot legal, and can this builder make this template?
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"canbuild needs one builder id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        Real canX = 0;
        Real canY = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, canX) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, canY))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }

        Real canAngle = 0.0f;
        if (queryGetValue(query, queryLength, "a", value, sizeof(value)) && !parseRealValue(value, canAngle))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad angle\"}");
            return;
        }

        Object *builder = TheGameLogic->findObjectByID(accepted[0]);
        if (builder == nullptr || TheBuildAssistant == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"unsupported\"}");
            return;
        }

        Coord3D pos;
        pos.x = canX;
        pos.y = canY;
        pos.z = 0;

        LegalBuildCode lbc = TheBuildAssistant->isLocationLegalToBuild(&pos, tpl, canAngle, BRIDGE_BUILD_FLAGS, builder, player);
        CanMakeType cmt = TheBuildAssistant->canMakeUnit(builder, tpl);

        snprintf(out, outSize, "{\"ok\":true,\"legal\":%s,\"code\":\"%s\",\"canMake\":\"%s\"}",
            (lbc == LBC_OK) ? "true" : "false", legalBuildCodeName(lbc), canMakeTypeName(cmt));
        return;
    }

    if (strcmp(kindValue, "scan") == 0 || strcmp(kindValue, "bestspot") == 0)
    {
        const Bool bestOnly = (strcmp(kindValue, "bestspot") == 0);

        // Read-only: walk a grid of candidate spots and let the engine decide.
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"scan needs one builder id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        Real centerX = 0;
        Real centerY = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, centerX) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, centerY))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }

        Real scanRadius = 0;
        if (!queryGetValue(query, queryLength, "r", value, sizeof(value)) ||
            !parseRealValue(value, scanRadius) || scanRadius < 0.0f)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad radius\"}");
            return;
        }

        // Step: default ~30 world units. It is floored at radius/12 so the grid
        // stays ~25 cells per axis even if a caller asks for a tiny step, which
        // keeps the per-frame cost and the reply size bounded.
        Real step = 30.0f;
        if (queryGetValue(query, queryLength, "step", value, sizeof(value)) && !parseRealValue(value, step))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad step\"}");
            return;
        }
        if (step <= 0.0f)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad step\"}");
            return;
        }
        Real minStep = scanRadius / 12.0f;
        if (minStep < 1.0f)
            minStep = 1.0f;
        if (step < minStep)
            step = minStep;
        // For a small circle the default 30 would skip over it entirely; never
        // let the step exceed the radius, so at least the centre lines are sampled.
        if (scanRadius > 0.0f && step > scanRadius)
            step = scanRadius;

        Object *builder = TheGameLogic->findObjectByID(accepted[0]);
        if (builder == nullptr || TheBuildAssistant == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"unsupported\"}");
            return;
        }

        BridgeScanHit legalHits[BRIDGE_SCAN_MAX];
        BridgeScanHit illegalHits[BRIDGE_SCAN_MAX];
        int legalCount = 0;
        int illegalCount = 0;

        int evaluated = scanBuildCircle(builder, player, tpl, centerX, centerY, scanRadius, step,
            legalHits, legalCount, illegalHits, illegalCount, BRIDGE_SCAN_MAX);
        (void)evaluated;

        if (bestOnly)
        {
            // "Best" = the legal spot closest to the requested centre (2D).
            int bestIndex = -1;
            Real bestDistSq = 0.0f;
            int i;
            for (i = 0; i < legalCount; ++i)
            {
                Real ddx = legalHits[i].x - centerX;
                Real ddy = legalHits[i].y - centerY;
                Real d2 = ddx * ddx + ddy * ddy;
                if (bestIndex < 0 || d2 < bestDistSq)
                {
                    bestIndex = i;
                    bestDistSq = d2;
                }
            }

            if (bestIndex < 0)
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"no legal spot\"}");
                return;
            }

            snprintf(out, outSize, "{\"ok\":true,\"best\":{\"x\":%.2f,\"y\":%.2f},\"code\":\"LBC_OK\"}",
                (double)legalHits[bestIndex].x, (double)legalHits[bestIndex].y);
            return;
        }

        // Full scan: emit the legal and illegal lists then the counts.
        int length = 0;
        appendFormat(out, outSize, length,
            "{\"ok\":true,\"center\":{\"x\":%.2f,\"y\":%.2f},\"radius\":%.2f,\"step\":%.2f,\"legal\":[",
            (double)centerX, (double)centerY, (double)scanRadius, (double)step);

        int i;
        for (i = 0; i < legalCount; ++i)
        {
            appendFormat(out, outSize, length, "%s{\"x\":%.2f,\"y\":%.2f,\"shroud\":\"%s\"}",
                (i > 0) ? "," : "", (double)legalHits[i].x, (double)legalHits[i].y,
                cellShroudName(legalHits[i].shroud));
        }

        appendFormat(out, outSize, length, "],\"illegal\":[");
        for (i = 0; i < illegalCount; ++i)
        {
            appendFormat(out, outSize, length, "%s{\"x\":%.2f,\"y\":%.2f,\"code\":\"%s\",\"shroud\":\"%s\"}",
                (i > 0) ? "," : "", (double)illegalHits[i].x, (double)illegalHits[i].y,
                legalBuildCodeName((LegalBuildCode)illegalHits[i].code), cellShroudName(illegalHits[i].shroud));
        }

        appendFormat(out, outSize, length, "],\"counts\":{\"legal\":%d,\"illegal\":%d}}",
            legalCount, illegalCount);
        return;
    }

    if (strcmp(kindValue, "heal") == 0 || strcmp(kindValue, "destroy") == 0 || strcmp(kindValue, "own") == 0)
    {
        if (acceptedCount <= 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"no units\"}");
            return;
        }

        // The radius option widens the action to every object of the issuing
        // player within that radius of the first id; without it, the listed ids.
        Real radius = 0.0f;
        Bool useRadius = FALSE;
        if (queryGetValue(query, queryLength, "radius", value, sizeof(value)))
        {
            if (!parseRealValue(value, radius) || radius < 0.0f)
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad radius\"}");
                return;
            }
            useRadius = TRUE;
        }

        ObjectID targets[BRIDGE_MAX_TARGETS];
        int targetCount = collectOwnedTargets(playerIndex, accepted, acceptedCount, useRadius, radius,
            targets, BRIDGE_MAX_TARGETS);
        if (targetCount <= 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"no units\"}");
            return;
        }

        int affected = 0;
        int ti;

        if (strcmp(kindValue, "heal") == 0)
        {
            for (ti = 0; ti < targetCount; ++ti)
            {
                Object *obj = TheGameLogic->findObjectByID(targets[ti]);
                if (obj != nullptr)
                {
                    obj->healCompletely();
                    ++affected;
                }
            }
            snprintf(out, outSize, "{\"ok\":true,\"healed\":%d}", affected);
            return;
        }

        if (strcmp(kindValue, "destroy") == 0)
        {
            for (ti = 0; ti < targetCount; ++ti)
            {
                Object *obj = TheGameLogic->findObjectByID(targets[ti]);
                if (obj != nullptr && !obj->isDestroyed())
                {
                    obj->kill();
                    ++affected;
                }
            }
            snprintf(out, outSize, "{\"ok\":true,\"destroyed\":%d}", affected);
            return;
        }

        // own: move each object onto the target player's team. Ownership lives in
        // the team, and Object::setTeam keeps team membership, the partition cell
        // and the radar entry consistent (Object.cpp:891-988).
        long toRaw = 0;
        if (!queryGetValue(query, queryLength, "to", value, sizeof(value)) ||
            !parseLongValue(value, toRaw) ||
            toRaw < 0 || toRaw >= (long)ThePlayerList->getPlayerCount())
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        Player *toPlayer = ThePlayerList->getNthPlayer((Int)toRaw);
        if (toPlayer == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        Team *toTeam = toPlayer->getDefaultTeam();
        if (toTeam == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"unsupported\"}");
            return;
        }

        for (ti = 0; ti < targetCount; ++ti)
        {
            Object *obj = TheGameLogic->findObjectByID(targets[ti]);
            if (obj != nullptr)
            {
                obj->setTeam(toTeam);
                ++affected;
            }
        }
        snprintf(out, outSize, "{\"ok\":true,\"owned\":%d}", affected);
        return;
    }

    if (strcmp(kindValue, "spawn") == 0)
    {
        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        Real spawnX = 0;
        Real spawnY = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, spawnX) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, spawnY))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }

        long ownerRaw = 0;
        if (!queryGetValue(query, queryLength, "owner", value, sizeof(value)) ||
            !parseLongValue(value, ownerRaw) ||
            ownerRaw < 0 || ownerRaw >= (long)ThePlayerList->getPlayerCount())
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        Player *ownerPlayer = ThePlayerList->getNthPlayer((Int)ownerRaw);
        if (ownerPlayer == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        Team *team = ownerPlayer->getDefaultTeam();
        if (team == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"unsupported\"}");
            return;
        }

        Object *obj = TheGameLogic->friend_createObject(tpl, OBJECT_STATUS_MASK_NONE, team);
        if (obj == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"create failed\"}");
            return;
        }

        // Register it with its team (a no-op when the constructor already did)
        // and place it at the requested spot.
        obj->setTeam(team);
        Coord3D pos;
        pos.x = spawnX;
        pos.y = spawnY;
        pos.z = 0;
        obj->setPosition(&pos);

        snprintf(out, outSize, "{\"ok\":true,\"id\":%d}", (int)obj->getID());
        return;
    }

    // ---- espionage: spies and counter-intelligence -----------------------
    // Four kinds share the block above the command-message orders because none
    // of them builds a command list: spy/spies/counterintel are bookkeeping,
    // and detect is a deterministic probability roll over that bookkeeping.
    espionageResetIfNeeded(TheGameLogic->getFrame());

    if (strcmp(kindValue, "spy") == 0)
    {
        // Mark exactly one owned unit as a spy with a mission, a level and an
        // optional operating area. "Marking" = record it here and, when the
        // template really carries the engine's StealthUpdate module, engage
        // that module so the unit is physically stealthed (StealthUpdate.h:144).
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"spy needs one spy id\"}");
            return;
        }

        Int spyLevel = BRIDGE_ESPIONAGE_MIN_LEVEL;
        if (queryGetValue(query, queryLength, "level", value, sizeof(value)))
        {
            long levelRaw = 0;
            if (!parseLongValue(value, levelRaw) ||
                levelRaw < BRIDGE_ESPIONAGE_MIN_LEVEL || levelRaw > BRIDGE_ESPIONAGE_MAX_LEVEL)
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad level\"}");
                return;
            }
            spyLevel = (Int)levelRaw;
        }

        char mission[BRIDGE_ESPIONAGE_MISSION_LEN];
        sanitizeToken(query, queryLength, "mission", mission, sizeof(mission));
        if (mission[0] == 0)
        {
            // Default mission: a scout, the one role every stealth template can
            // already perform with a plain move order.
            strcpy(mission, "scout");
        }

        Real areaX = 0.0f;
        Real areaY = 0.0f;
        Bool haveArea = FALSE;
        if (queryGetValue(query, queryLength, "x", value, sizeof(value)) && parseRealValue(value, areaX) &&
            queryGetValue(query, queryLength, "y", value, sizeof(value)) && parseRealValue(value, areaY))
        {
            haveArea = TRUE;
        }

        Object *spyObj = TheGameLogic->findObjectByID(accepted[0]);
        if (spyObj == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"no unit\"}");
            return;
        }

        // Turn on the engine's real stealth when the template has it. Units
        // without a StealthUpdate module are recorded but stay visible; the
        // reply says so plainly with stealthed:false.
        Bool stealthed = FALSE;
        StealthUpdate *stealth = spyObj->getStealth();
        if (stealth != nullptr)
        {
            if (!spyObj->testStatus(OBJECT_STATUS_STEALTHED))
                stealth->receiveGrant(TRUE, 0);
            stealthed = spyObj->testStatus(OBJECT_STATUS_STEALTHED) ? TRUE : FALSE;
        }

        int slot = espionageFindOrAllocSpy(accepted[0]);
        if (slot < 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"spy table full\"}");
            return;
        }

        BridgeSpyRecord &rec = s_bridgeSpies[slot];
        rec.active = TRUE;
        rec.owner = playerIndex;
        rec.id = accepted[0];
        rec.level = spyLevel;
        strncpy(rec.mission, mission, sizeof(rec.mission) - 1);
        rec.mission[sizeof(rec.mission) - 1] = 0;
        rec.hasArea = haveArea;
        rec.areaX = areaX;
        rec.areaY = areaY;

        snprintf(out, outSize,
            "{\"ok\":true,\"spy\":%d,\"mission\":\"%s\",\"level\":%d,\"stealthed\":%s,\"hasArea\":%s}",
            (int)accepted[0], rec.mission, spyLevel,
            stealthed ? "true" : "false", haveArea ? "true" : "false");
        return;
    }

    if (strcmp(kindValue, "spies") == 0)
    {
        // List this player's live spies with their engine detection state.
        // "detected" is the engine's own OBJECT_STATUS_DETECTED bit, which a
        // StealthDetectorUpdate sets on the object when it is in range
        // (StealthDetectorUpdate.cpp:308); it is the honest "an enemy sees me".
        int length = 0;
        int emitted = 0;
        appendFormat(out, outSize, length, "{\"ok\":true,\"player\":%d,\"spies\":[", playerIndex);

        int i;
        for (i = 0; i < BRIDGE_ESPIONAGE_MAX_SPIES; ++i)
        {
            BridgeSpyRecord &rec = s_bridgeSpies[i];
            if (!rec.active)
                continue;

            Object *spyObj = TheGameLogic->findObjectByID(rec.id);
            if (spyObj == nullptr || spyObj->getControllingPlayer() != player)
            {
                rec.active = FALSE;	// dead, removed, or no longer this player's
                continue;
            }

            const Coord3D *pos = spyObj->getPosition();
            Real sx = (pos != nullptr) ? pos->x : 0.0f;
            Real sy = (pos != nullptr) ? pos->y : 0.0f;

            char typeName[48];
            const ThingTemplate *tpl = spyObj->getTemplate();
            sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", typeName, (int)sizeof(typeName));

            Bool detected = spyObj->testStatus(OBJECT_STATUS_DETECTED) ? TRUE : FALSE;

            appendFormat(out, outSize, length,
                "%s{\"id\":%d,\"type\":\"%s\",\"mission\":\"%s\",\"level\":%d,\"x\":%.2f,\"y\":%.2f,\"detected\":%s",
                (emitted > 0) ? "," : "", (int)rec.id, typeName, rec.mission, rec.level,
                (double)sx, (double)sy, detected ? "true" : "false");
            if (rec.hasArea)
                appendFormat(out, outSize, length, ",\"ax\":%.2f,\"ay\":%.2f",
                    (double)rec.areaX, (double)rec.areaY);
            appendFormat(out, outSize, length, "}");
            ++emitted;
        }

        appendFormat(out, outSize, length, "],\"count\":%d}", emitted);
        return;
    }

    if (strcmp(kindValue, "detect") == 0)
    {
        // The detection tool: a probabilistic sweep. The roll is a pure hash of
        // (tick, searcher, spy id, power, level) -- never the engine RNG -- so
        // it is deterministic per tick and testable, and cannot desync a match.
        Real centerX = 0;
        Real centerY = 0;
        Real sweepRadius = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, centerX) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, centerY))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }
        if (!queryGetValue(query, queryLength, "r", value, sizeof(value)) ||
            !parseRealValue(value, sweepRadius) || sweepRadius < 0.0f)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad radius\"}");
            return;
        }

        // Power defaults to the player's counter-intelligence level (1 if unset).
        int power = espionageCounterintelLevel(playerIndex);
        if (queryGetValue(query, queryLength, "power", value, sizeof(value)))
        {
            long powerRaw = 0;
            if (!parseLongValue(value, powerRaw) ||
                powerRaw < BRIDGE_ESPIONAGE_MIN_LEVEL || powerRaw > BRIDGE_ESPIONAGE_MAX_LEVEL)
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad power\"}");
                return;
            }
            power = (Int)powerRaw;
        }

        // Default is strict: a sweep reveals only the spies it actually found.
        // Listing every candidate (with found:false) exposes the id and type of
        // spies that were NOT found, which leaks "an enemy spy is near". Pass
        // strict=0 to get that verbose listing back, for debugging only.
        Bool verbose = FALSE;
        if (queryGetValue(query, queryLength, "strict", value, sizeof(value)))
        {
            long strictRaw = 1;
            if (!parseLongValue(value, strictRaw))
            {
                snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad strict\"}");
                return;
            }
            verbose = (strictRaw == 0) ? TRUE : FALSE;
        }

        const unsigned int tick = TheGameLogic->getFrame();
        const Real radiusSq = sweepRadius * sweepRadius;

        int length = 0;
        int searched = 0;
        int foundCount = 0;
        int emitted = 0;
        appendFormat(out, outSize, length,
            "{\"ok\":true,\"x\":%.2f,\"y\":%.2f,\"r\":%.2f,\"power\":%d,\"verbose\":%s,\"spies\":[",
            (double)centerX, (double)centerY, (double)sweepRadius, power,
            verbose ? "true" : "false");

        int i;
        for (i = 0; i < BRIDGE_ESPIONAGE_MAX_SPIES; ++i)
        {
            BridgeSpyRecord &rec = s_bridgeSpies[i];
            if (!rec.active || rec.owner == playerIndex)
                continue;	// only look for enemy spies

            Object *spyObj = TheGameLogic->findObjectByID(rec.id);
            if (spyObj == nullptr || spyObj->getControllingPlayer() == nullptr ||
                spyObj->getControllingPlayer()->getPlayerIndex() != rec.owner)
            {
                rec.active = FALSE;	// stale record, drop it
                continue;
            }

            // Only spies inside the swept radius are candidates at all.
            const Coord3D *pos = spyObj->getPosition();
            if (pos == nullptr)
                continue;
            Real ddx = pos->x - centerX;
            Real ddy = pos->y - centerY;
            if (ddx * ddx + ddy * ddy > radiusSq)
                continue;

            ++searched;

            char typeName[48];
            const ThingTemplate *tpl = spyObj->getTemplate();
            sanitizeName((tpl != nullptr) ? tpl->getName().str() : "", typeName, (int)sizeof(typeName));

            int chance = espionageChancePct(power, rec.level);
            unsigned int mixed = (unsigned int)(power * 16 + rec.level);
            unsigned int roll = espionageHash(tick, (unsigned int)playerIndex, (unsigned int)rec.id, mixed) % 100u;
            Bool found = ((int)roll < chance) ? TRUE : FALSE;

            if (found)
                ++foundCount;

            // Strict (the default) emits a found spy only. The verbose listing a
            // caller asks for with strict=0 also emits the candidates that were
            // NOT found, purely for debugging.
            if (verbose || found)
            {
                appendFormat(out, outSize, length, "%s{\"id\":%d,\"type\":\"%s\",\"found\":%s",
                    (emitted > 0) ? "," : "", (int)rec.id, typeName, found ? "true" : "false");

                if (found)
                {
                    // Position is only revealed for a spy the sweep actually found.
                    appendFormat(out, outSize, length, ",\"x\":%.2f,\"y\":%.2f", (double)pos->x, (double)pos->y);
                }
                appendFormat(out, outSize, length, "}");
                ++emitted;
            }
        }

        appendFormat(out, outSize, length, "],\"searched\":%d,\"found\":%d}", searched, foundCount);
        return;
    }

    if (strcmp(kindValue, "counterintel") == 0)
    {
        // Set the player's counter-intelligence level; it becomes the default
        // power of that player's k=detect sweeps.
        long levelRaw = 0;
        if (!queryGetValue(query, queryLength, "level", value, sizeof(value)) ||
            !parseLongValue(value, levelRaw) ||
            levelRaw < BRIDGE_ESPIONAGE_MIN_LEVEL || levelRaw > BRIDGE_ESPIONAGE_MAX_LEVEL)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad level\"}");
            return;
        }

        if (playerIndex >= 0 && playerIndex < BRIDGE_ESPIONAGE_MAX_PLAYERS)
            s_bridgeCounterintel[playerIndex] = (int)levelRaw;

        snprintf(out, outSize, "{\"ok\":true,\"player\":%d,\"level\":%d}",
            playerIndex, (int)levelRaw);
        return;
    }

    // ---- population / housing read (no command list) ---------------------
    // Read-only. Every field is derived by computePops; "housing" is our own
    // capacity model (houses * BRIDGE_HOUSING_PER_HOUSE), not engine truth.
    if (strcmp(kindValue, "pops") == 0)
    {
        BridgePops pops;
        computePops(player, pops);
        snprintf(out, outSize,
            "{\"ok\":true,\"player\":%d,\"workers\":%d,\"houses\":%d,\"civilians\":%d,\"housing\":%d,\"idle\":%d,\"buildings\":%d,\"units\":%d}",
            playerIndex, pops.workers, pops.houses, pops.civilians, pops.housing,
            pops.idle, pops.buildings, pops.units);
        return;
    }

    // ---- money transfer: tribute / aid / buying peace --------------------
    // Money moves p -> to. The engine exposes no Money::setCash; the established
    // pattern is withdraw from one player and deposit into the other (Money.h:79,
    // :80). withdraw returns the amount it actually took and never goes into
    // debt, so the source balance is checked first and only what moved is
    // deposited. A transfer is not economy income, so trackIncome is FALSE -- the
    // same choice ScriptActions::doSetMoney makes (ScriptActions.cpp:4075-4076).
    if (strcmp(kindValue, "funds") == 0)
    {
        long toRaw = 0;
        if (!queryGetValue(query, queryLength, "to", value, sizeof(value)) ||
            !parseLongValue(value, toRaw) ||
            toRaw < 0 || toRaw >= (long)ThePlayerList->getPlayerCount())
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        Player *toPlayer = ThePlayerList->getNthPlayer((Int)toRaw);
        Money *fromMoney = player->getMoney();
        Money *toMoney = (toPlayer != nullptr) ? toPlayer->getMoney() : nullptr;
        if (fromMoney == nullptr || toMoney == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        long amountRaw = 0;
        if (!queryGetValue(query, queryLength, "amount", value, sizeof(value)) ||
            !parseLongValue(value, amountRaw) ||
            amountRaw <= 0 || amountRaw > BRIDGE_MAX_AMOUNT)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad amount\"}");
            return;
        }

        if (fromMoney->countMoney() < (UnsignedInt)amountRaw)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"insufficient funds\"}");
            return;
        }

        UnsignedInt moved = fromMoney->withdraw((UnsignedInt)amountRaw, FALSE);
        toMoney->deposit(moved, FALSE, FALSE);
        snprintf(out, outSize, "{\"ok\":true,\"from\":%d,\"to\":%d,\"amount\":%u}",
            playerIndex, (int)toRaw, (unsigned int)moved);
        return;
    }

    // ---- set a player's money outright (operator panel / testing) --------
    // Reaches an exact target with the same withdraw-then-deposit technique as
    // ScriptActions::doSetMoney (ScriptActions.cpp:4075-4076). Amount 0 is valid.
    if (strcmp(kindValue, "setfunds") == 0)
    {
        long amountRaw = 0;
        if (!queryGetValue(query, queryLength, "amount", value, sizeof(value)) ||
            !parseLongValue(value, amountRaw) ||
            amountRaw < 0 || amountRaw > BRIDGE_MAX_AMOUNT)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad amount\"}");
            return;
        }

        Money *m = player->getMoney();
        if (m == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad player\"}");
            return;
        }

        m->withdraw(m->countMoney(), FALSE);
        m->deposit((UnsignedInt)amountRaw, FALSE, FALSE);
        snprintf(out, outSize, "{\"ok\":true,\"player\":%d,\"amount\":%u}",
            playerIndex, (unsigned int)m->countMoney());
        return;
    }

    // The command-message orders below all act on the issuing player's own
    // current selection, so they need at least one owned, live id.
    if (acceptedCount <= 0)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"no units\"}");
        return;
    }

    GameMessage::Type orderType = GameMessage::MSG_INVALID;
    Coord3D location;
    location.x = 0;
    location.y = 0;
    location.z = 0;
    ObjectID attackTarget = (ObjectID)0;
    Int  orderTemplateID = 0;		// MSG_QUEUE_UNIT_CREATE / MSG_DOZER_CONSTRUCT
    Int  orderProductionID = 0;		// MSG_QUEUE_UNIT_CREATE
    Real orderAngle = 0.0f;		// MSG_DOZER_CONSTRUCT

    if (strcmp(kindValue, "move") == 0)
    {
        Real xValue = 0;
        Real yValue = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, xValue) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, yValue))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }
        location.x = xValue;
        location.y = yValue;
        location.z = 0;
        orderType = GameMessage::MSG_DO_MOVETO;
    }
    else if (strcmp(kindValue, "attack") == 0)
    {
        long targetRaw = 0;
        if (!queryGetValue(query, queryLength, "target", value, sizeof(value)) ||
            !parseLongValue(value, targetRaw) || targetRaw < 0 ||
            TheGameLogic->findObjectByID((ObjectID)targetRaw) == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad target\"}");
            return;
        }
        attackTarget = (ObjectID)targetRaw;
        orderType = GameMessage::MSG_DO_ATTACK_OBJECT;
    }
    else if (strcmp(kindValue, "train") == 0)
    {
        // The logic reads the producer from the *current selection*, so exactly one
        // id (the producer) is required; passing several is refused with this text.
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"train needs one producer id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        // The producer must own a production interface; its requestUniqueUnitID()
        // reserves the queue slot, exactly the call the control bar makes.
        Object *producer = TheGameLogic->findObjectByID(accepted[0]);
        ProductionUpdateInterface *pu = (producer != nullptr) ? producer->getProductionUpdateInterface() : nullptr;
        if (pu == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad producer\"}");
            return;
        }

        orderTemplateID = (Int)tpl->getTemplateID();
        orderProductionID = (Int)pu->requestUniqueUnitID();
        orderType = GameMessage::MSG_QUEUE_UNIT_CREATE;
    }
    else if (strcmp(kindValue, "build") == 0)
    {
        // One dozer/worker places one structure; the logic takes the builder from
        // the *current selection*, so exactly one id is required and several are
        // refused with this text.
        if (acceptedCount != 1)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"build needs one dozer id\"}");
            return;
        }

        char templateValue[BRIDGE_ORDER_VALUE];
        if (TheThingFactory == nullptr ||
            !queryGetValue(query, queryLength, "tt", templateValue, sizeof(templateValue)) ||
            templateValue[0] == 0)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        const ThingTemplate *tpl = TheThingFactory->findTemplate(AsciiString(templateValue));
        if (tpl == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad template\"}");
            return;
        }

        Real xValue = 0;
        Real yValue = 0;
        if (!queryGetValue(query, queryLength, "x", value, sizeof(value)) || !parseRealValue(value, xValue) ||
            !queryGetValue(query, queryLength, "y", value, sizeof(value)) || !parseRealValue(value, yValue))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad coords\"}");
            return;
        }

        // The angle is optional; when absent the structure faces 0.
        orderAngle = 0.0f;
        if (queryGetValue(query, queryLength, "a", value, sizeof(value)) && !parseRealValue(value, orderAngle))
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad angle\"}");
            return;
        }

        location.x = xValue;
        location.y = yValue;
        location.z = 0;

        // Pre-validate with the engine's own checks (BuildAssistant.h:150 /:183)
        // so an illegal spot is refused here with the engine's reason instead of
        // silently doing nothing once the command reaches the logic.
        Object *builder = TheGameLogic->findObjectByID(accepted[0]);
        if (builder == nullptr || TheBuildAssistant == nullptr)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"cannot build\",\"code\":\"LBC_GENERIC_FAILURE\",\"canMake\":\"CANMAKE_NO_PREREQ\"}");
            return;
        }

        LegalBuildCode lbc = TheBuildAssistant->isLocationLegalToBuild(&location, tpl, orderAngle, BRIDGE_BUILD_FLAGS, builder, player);
        CanMakeType cmt = TheBuildAssistant->canMakeUnit(builder, tpl);
        if (lbc != LBC_OK || cmt != CANMAKE_OK)
        {
            snprintf(out, outSize, "{\"ok\":false,\"error\":\"cannot build\",\"code\":\"%s\",\"canMake\":\"%s\"}",
                legalBuildCodeName(lbc), canMakeTypeName(cmt));
            return;
        }

        orderTemplateID = (Int)tpl->getTemplateID();
        orderType = GameMessage::MSG_DOZER_CONSTRUCT;
    }
    else
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"bad order\"}");
        return;
    }

    // ---- build the command list -----------------------------------------
    CommandList *list = new CommandList();
    if (list == nullptr)
    {
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }

    GameMessage *selectMessage = newInstance(GameMessage)(GameMessage::MSG_CREATE_SELECTED_GROUP_NO_SOUND);
    GameMessage *orderMessage = nullptr;

    if (selectMessage != nullptr)
    {
        selectMessage->friend_setPlayerIndex(playerIndex);
        selectMessage->appendBooleanArgument(TRUE);	// TRUE = replace the selection
        int i;
        for (i = 0; i < acceptedCount; ++i)
            selectMessage->appendObjectIDArgument(accepted[i]);
        list->appendMessage(selectMessage);

        orderMessage = newInstance(GameMessage)(orderType);
    }

    if (orderMessage != nullptr)
    {
        orderMessage->friend_setPlayerIndex(playerIndex);
        if (orderType == GameMessage::MSG_DO_MOVETO)
        {
            orderMessage->appendLocationArgument(location);
        }
        else if (orderType == GameMessage::MSG_DO_ATTACK_OBJECT)
        {
            orderMessage->appendObjectIDArgument(attackTarget);
        }
        else if (orderType == GameMessage::MSG_QUEUE_UNIT_CREATE)
        {
            // The producer is taken from the selection above; append the template
            // id then the reserved production id (ControlBarCommandProcessing).
            orderMessage->appendIntegerArgument(orderTemplateID);
            orderMessage->appendIntegerArgument(orderProductionID);
        }
        else if (orderType == GameMessage::MSG_DOZER_CONSTRUCT)
        {
            // Template id, world location, then facing angle -- the order
            // PlaceEventTranslator uses for MSG_DOZER_CONSTRUCT.
            orderMessage->appendIntegerArgument(orderTemplateID);
            orderMessage->appendLocationArgument(location);
            orderMessage->appendRealArgument(orderAngle);
        }
        list->appendMessage(orderMessage);
    }

    if (selectMessage == nullptr || orderMessage == nullptr)
    {
        // delete of the list destroys whatever was attached to it.
        delete list;
        snprintf(out, outSize, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }

    // Run the command through the same entry point the network command list
    // uses. The messages are owned by the list, so it is destroyed afterwards.
    TheGameLogic->processCommandList(list);
    delete list;

    snprintf(out, outSize, "{\"ok\":true,\"issued\":%d}", acceptedCount);
}

void BridgeServer::shutdown()
{
    if (!m_initialized)
        return;

    for (int i = 0; i < BRIDGE_MAX_CLIENTS; ++i)
        closeClient(i);

    if (m_listenSocket != INVALID_SOCKET)
    {
        closesocket(m_listenSocket);
        m_listenSocket = INVALID_SOCKET;
    }

    WSACleanup();
    m_initialized = false;
}
