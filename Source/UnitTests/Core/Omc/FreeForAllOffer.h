// Copyright 2026 YouGame
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Exact decoded makeOffer payload from Rooms' synthetic four-player fixture.
namespace OmcMeshTests
{
inline constexpr char FFA_OFFER[] =
    R"json({"claim":"e12f8b6883d7c1aba3eeaf6e70c88938","issuer":"rooms.example","deadline":1798)json"
    R"json(091893,"game":"22222222-2222-4222-8222-222222222222","code":"omcaaaaa","matchId":"1d)json"
    R"json(b4b5f1-bf5b-4947-81ce-7f28fb1c2840","revision":8,"compatibility":"omc-1:pplus-ffa:b0)json"
    R"json(123456789abcdef:t:yg","mode":"ffa","k":4,"min":4,"maxLocal":1,"declaration":{"id":"f)json"
    R"json(fa","pool":"omc-1:pplus-ffa","players":4,"teams":4,"minPeers":4,"maxPeers":4,"profil)json"
    R"json(e":"PPLUS321","omcProfile":"brawl-pplus@0","portTeams":[255,255,255,255],"major":1,")json"
    R"json(codeRoom":true,"home":"22222222-2222-4222-8222-222222222222","policy":"void_all","qu)json"
    R"json(eue":0,"friends":1,"replay":0},"peers":[{"player":"a","playerKey":"aaaaaaaaaaaaaaaaa)json"
    R"json(aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","session":"111111111111111111111111)json"
    R"json(1111111111111111111111111111111111111111","fingerprint":"eeeeeeeeeeeeeeeeeeeeeeeeeee)json"
    R"json(eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},{"player":"b","playerKey":"bbbbbbbbbbbbbbbbb)json"
    R"json(bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb","session":"222222222222222222222222)json"
    R"json(2222222222222222222222222222222222222222","fingerprint":"eeeeeeeeeeeeeeeeeeeeeeeeeee)json"
    R"json(eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},{"player":"c","playerKey":"ccccccccccccccccc)json"
    R"json(ccccccccccccccccccccccccccccccccccccccccccccccc","session":"333333333333333333333333)json"
    R"json(3333333333333333333333333333333333333333","fingerprint":"eeeeeeeeeeeeeeeeeeeeeeeeeee)json"
    R"json(eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"},{"player":"d","playerKey":"ddddddddddddddddd)json"
    R"json(ddddddddddddddddddddddddddddddddddddddddddddddd","session":"444444444444444444444444)json"
    R"json(4444444444444444444444444444444444444444","fingerprint":"eeeeeeeeeeeeeeeeeeeeeeeeeee)json"
    R"json(eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee"}],"rows":[{"port":0,"peer":0,"seat":0,"team":)json"
    R"json(255},{"port":1,"peer":1,"seat":0,"team":255},{"port":2,"peer":2,"seat":0,"team":255})json"
    R"json(,{"port":3,"peer":3,"seat":0,"team":255}],"rosterHash":"881cd9415de8b5c21160b5ea135b)json"
    R"json(681a680e24d718d1d67cb5cc0fbc86eb1b97","pool":"omc-1:pplus-ffa","teams":[255,255,255,)json"
    R"json(255],"slug":"sandbox-sumo","room":"omcaaaaa","queue":"private","ids":["a","b","c","d)json"
    R"json("],"rosterDigest":"881cd9415de8b5c21160b5ea135b681a680e24d718d1d67cb5cc0fbc86eb1b97")json"
    R"json(})json";
}  // namespace OmcMeshTests
