package reqside

import (
	"testing"

	"d4ro/internal/rooms"
	"d4ro/internal/wire"
)

func TestCrossplayEndToEndRoomsMembersProbeAndFriends(t *testing.T) {
	const (
		pcBuild   = "0.4.54"
		xboxBuild = "360-rev1-1"
		cpGroup   = "rev1-1"
	)
	se := newServeEnv(t, func(c *ServeConfig) {
		c.Rooms.Cap = 4
		c.Handshake.Builds = []Build{
			{Id: pcBuild, CrossplayGroup: cpGroup},
			{Id: xboxBuild, CrossplayGroup: cpGroup, Console: true},
			{Id: "pc-nogroup"},
		}
	})

	pcA := se.signIn("PCALPHA", 11, signOpt{build: pcBuild})
	xbox := se.signIn("XBOXONE", 12, signOpt{build: xboxBuild})
	pcNoGrp := se.signIn("PCNOGRP", 13, signOpt{build: "pc-nogroup"})

	// Sync friends between PC and Xbox.
	syncFriends(t, pcA)
	syncFriends(t, xbox)
	makeFriendsSynced(t, pcA, xbox)

	// 1. PC creates a normal (non-crossplay) room: invisible to Xbox, FriendFlagSameBuild NOT set, ROOM_LOOKUP returns WrongBuild, ROOM_PROBE_REQ refused.
	sidNormal := [8]byte{'N', 'O', 'R', 'M', 0, 0, 0, 1}
	recNormal, _ := wire.EncodeRecord(map[string]string{"mode": "single"})
	seq := pcA.send(wire.TypeRoomCreate, wire.RoomCreate{Sid: sidNormal, PublicSlots: 4, Record: recNormal}.Marshal())
	_ = pcA.expect(wire.TypeMembers)
	rc, err := wire.UnmarshalRoomCreated(pcA.expect(wire.TypeRoomCreated).Body)
	if err != nil || rc.Req != seq || rc.Status != rooms.StatusDone {
		t.Fatalf("normal RoomCreate = (%+v, %v)", rc, err)
	}
	pe := readPresencePush(t, xbox)
	if pe.Flags&wire.FriendFlagInRoom == 0 {
		t.Fatalf("expected Xbox to see PC in room, got flags=0x%x", pe.Flags)
	}
	if pe.Flags&wire.FriendFlagSameBuild != 0 {
		t.Fatalf("normal PC room should NOT set FriendFlagSameBuild for Xbox, got flags=0x%x", pe.Flags)
	}

	sSeq := xbox.send(wire.TypeRoomSearch, wire.RoomSearch{Max: 25}.Marshal())
	rl, err := wire.UnmarshalRoomList(xbox.expect(wire.TypeRoomList).Body)
	if err != nil || rl.Req != sSeq || len(rl.Rooms) != 0 {
		t.Fatalf("Xbox search on normal PC room = (%+v, %v), want 0 rooms", rl, err)
	}

	lSeq := xbox.send(wire.TypeRoomLookup, wire.RoomLookup{Sid: sidNormal}.Marshal())
	lr, err := wire.UnmarshalRoomLookupResult(xbox.expect(wire.TypeRoomLookupResult).Body)
	if err != nil || lr.Req != lSeq || lr.Status != wire.RoomLookupStatusWrongBuild {
		t.Fatalf("Xbox lookup on normal PC room = (%+v, %v), want WrongBuild", lr, err)
	}

	pSeq := xbox.send(wire.TypeRoomProbeReq, wire.RoomProbeReq{Sid: sidNormal}.Marshal())
	pg, err := wire.UnmarshalRoomProbeGrant(xbox.expect(wire.TypeRoomProbeGrant).Body)
	if err != nil || pg.Req != pSeq || pg.Status != rooms.StatusRefused {
		t.Fatalf("Xbox probe on normal PC room = (%+v, %v), want StatusRefused", pg, err)
	}

	// Delete normal room.
	dSeq := pcA.send(wire.TypeRoomDelete, wire.RoomDelete{Sid: sidNormal}.Marshal())
	if st := ack(t, pcA.next(), dSeq); st != StatusOk {
		t.Fatalf("delete normal room ack=%d", st)
	}
	_ = readPresencePush(t, xbox)

	// 2. Xbox creates a crossplay room (omitting rpo_crossplay -> server forces rpo_crossplay="1").
	sidCP := [8]byte{'X', 'P', 'L', 'A', 'Y', 0, 0, 1}
	cSeq := xbox.send(wire.TypeRoomCreate, wire.RoomCreate{Sid: sidCP, PublicSlots: 2, Record: recNormal}.Marshal())
	mHost, err := wire.UnmarshalMembers(xbox.expect(wire.TypeMembers).Body)
	if err != nil || len(mHost.Members) != 1 || mHost.Members[0].Flags&wire.MemberFlagConsole == 0 || mHost.Members[0].Flags&wire.MemberFlagHost == 0 {
		t.Fatalf("Xbox host MEMBERS = (%+v, %v), want Host|Console", mHost, err)
	}
	rc2, err := wire.UnmarshalRoomCreated(xbox.expect(wire.TypeRoomCreated).Body)
	if err != nil || rc2.Req != cSeq || rc2.Status != rooms.StatusDone {
		t.Fatalf("Xbox RoomCreate = (%+v, %v)", rc2, err)
	}

	// PC friend gets presence push with FriendFlagSameBuild SET!
	pe2 := readPresencePush(t, pcA)
	if pe2.Flags&wire.FriendFlagSameBuild == 0 || pe2.Sid != sidCP {
		t.Fatalf("PC presence push for Xbox crossplay room = %+v, want FriendFlagSameBuild", pe2)
	}

	// pcNoGrp cannot see Xbox room; pcA sees it with rpo_crossplay="1".
	snSeq := pcNoGrp.send(wire.TypeRoomSearch, wire.RoomSearch{Max: 25}.Marshal())
	rln, _ := wire.UnmarshalRoomList(pcNoGrp.expect(wire.TypeRoomList).Body)
	if rln.Req != snSeq || len(rln.Rooms) != 0 {
		t.Fatalf("pcNoGrp saw crossplay room: %+v", rln)
	}

	spSeq := pcA.send(wire.TypeRoomSearch, wire.RoomSearch{Max: 25}.Marshal())
	rlp, err := wire.UnmarshalRoomList(pcA.expect(wire.TypeRoomList).Body)
	if err != nil || rlp.Req != spSeq || len(rlp.Rooms) != 1 {
		t.Fatalf("pcA search = (%+v, %v), want 1 crossplay room", rlp, err)
	}
	recMap, err := wire.DecodeRecord(rlp.Rooms[0].Record)
	if err != nil || recMap["rpo_crossplay"] != "1" {
		t.Fatalf("crossplay room record = (%+v, %v), want rpo_crossplay=1", recMap, err)
	}

	// pcA probes (passes via LookupFor!) and joins Xbox room.
	ppSeq := pcA.send(wire.TypeRoomProbeReq, wire.RoomProbeReq{Sid: sidCP}.Marshal())
	ppg, err := wire.UnmarshalRoomProbeGrant(pcA.expect(wire.TypeRoomProbeGrant).Body)
	if err != nil || ppg.Req != ppSeq || ppg.Status != rooms.StatusDone {
		t.Fatalf("pcA probe on Xbox crossplay room = (%+v, %v), want StatusDone", ppg, err)
	}

	jSeq := pcA.send(wire.TypeRoomJoin, wire.RoomJoin{Sid: sidCP}.Marshal())
	var gotMembers wire.Members
	for i := 0; i < 2; i++ {
		f := pcA.next()
		switch f.Type {
		case wire.TypeMembers:
			gotMembers, err = wire.UnmarshalMembers(f.Body)
			if err != nil {
				t.Fatalf("UnmarshalMembers: %v", err)
			}
		case wire.TypeRoomJoined:
			rj, err := wire.UnmarshalRoomJoined(f.Body)
			if err != nil || rj.Req != jSeq || rj.Status != rooms.StatusDone {
				t.Fatalf("pcA RoomJoined = (%+v, %v)", rj, err)
			}
		default:
			t.Fatalf("unexpected frame type %d during join", f.Type)
		}
	}
	if len(gotMembers.Members) != 2 {
		t.Fatalf("expected 2 members, got %+v", gotMembers.Members)
	}
	// Member 0 is Xbox host (Console flag set), Member 1 is PC joiner (Console flag clear).
	if gotMembers.Members[0].Number != xbox.w.Number || gotMembers.Members[0].Flags&wire.MemberFlagConsole == 0 {
		t.Fatalf("member 0 = %+v, want Xbox with MemberFlagConsole", gotMembers.Members[0])
	}
	if gotMembers.Members[1].Number != pcA.w.Number || gotMembers.Members[1].Flags&wire.MemberFlagConsole != 0 {
		t.Fatalf("member 1 = %+v, want PC without MemberFlagConsole", gotMembers.Members[1])
	}
}

func TestConfigRejectsConsoleWithoutCrossplayGroup(t *testing.T) {
	e := newEnv(t)
	e.cfg.Builds = []Build{{Id: "360-bad", Console: true}}
	if err := e.cfg.Check(); err == nil {
		t.Fatalf("expected Config.Check to reject Console=true with empty CrossplayGroup")
	}
}
