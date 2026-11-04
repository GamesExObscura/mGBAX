/* SPDX-License-Identifier: MPL-2.0 */
#include "PokemonRadio.h"
#include "PokemonGameSync.h"
#include <QCoreApplication>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <mgba/internal/gba/sio/rfu.h>
#include <array>
#include <vector>
#include <QtEndian>
#include <mgba/internal/gba/gba.h>
#include <cstdio>

namespace QGBA {
int runPokemonRadioTest() {
	QJsonObject results; bool passed = true; unsigned packets = 0;
	auto check = [&](const char* name, bool ok) { results[name] = ok; passed &= ok; if (!ok) std::fprintf(stderr,"FAIL: %s\n",name); };
	QString session(64,'a'); std::array<std::unique_ptr<PokemonRadio>,5> radios;
	for (unsigned i=0;i<5;++i) radios[i] = std::make_unique<PokemonRadio>(i,session,nullptr);
	for (unsigned i=0;i<5;++i) QObject::connect(radios[i].get(), &PokemonRadio::packet, radios[i].get(), [&,i](const QJsonObject& packet) {
		++packets; check("allGeneratedPacketsValid",PokemonRadio::validPacket(packet));
		int target=packet["to"].toInt();
		for (unsigned j=0;j<5;++j) if (j!=i && (target<0 || target==int(j))) radios[j]->receive(i,packet);
	},Qt::DirectConnection);
	auto pump = [&]() { for (unsigned n=0;n<3;++n) for (auto& r:radios) r->diagnosticPump(); };
	for (auto& r:radios) r->membership(31); pump();
	// A powered game can spend minutes saving without another adapter access.
	// Room heartbeats and changing advertisements remain bounded in that gap.
	QJsonObject idleState{{"op","state"},{"id",int(reinterpret_cast<GBASIORFU*>(radios[1]->driver())->room->peers[1].id)},
		{"session",session},{"to",-1},{"hosting",true},{"open",true},{"config",0},
		{"broadcast",QJsonArray{0,0,0,0,0,0}},{"children",QJsonArray{-1,-1,-1,-1}}};
	for (unsigned n=0;n<10000;++n) {
		idleState["broadcast"] = QJsonArray{int(n),0,0,0,0,0};
		radios[0]->receive(1,idleState); radios[0]->membership(31);
	}
	pump();
	check("idleAdapterKeepsOnlyLatestAdvertisement",reinterpret_cast<GBASIORFU*>(radios[0]->driver())->room->peers[1].broadcast[0]==9999);
	QJsonArray ids;
	for (unsigned i=0;i<5;++i) {
		radios[i]->diagnosticCommand(0x16,{0x00110000+i,1,2,3,4,5});
		radios[i]->diagnosticCommand(0x19);
		auto* r=reinterpret_cast<GBASIORFU*>(radios[i]->driver()); ids.append(int(r->room->peers[i].id));
	}
	pump();
	quint16 hostId=quint16(ids[0].toInt());
	for (unsigned i=1;i<5;++i) {
		radios[i]->diagnosticCommand(0x1b); radios[i]->diagnosticCommand(0x1c);
		auto scan=radios[i]->diagnosticCommand(0x1d); check("discoveryUsesCachedAdvertisements",scan.size()==1+int(5-i)*7);
		radios[i]->diagnosticCommand(0x1e); radios[i]->diagnosticCommand(0x1f,{hostId});
		auto before=radios[i]->diagnosticCommand(0x20); check("joinRequiresParentAcceptance",before.size()==2 && before[1]==0x01000000);
		pump(); auto joined=radios[i]->diagnosticCommand(0x21);
		check("parentAssignsFourDistinctSlots",joined.size()==2 && ((joined[1]>>16)&255)==i-1);
		pump();
	}
	check("fivePlayersConnected",radios[0]->diagnosticCommand(0x1a).size()==5);
	for (unsigned i=1;i<5;++i) radios[i]->diagnosticCommand(0x25,{4U<<(8+(i-1)*5),0xaabb0000+i});
	radios[0]->diagnosticCommand(0x25,{4,0x12345678});
	bool early=true;for(unsigned i=1;i<5;++i)early &= radios[i]->diagnostics()["airAcknowledgements"].toInt()==1;
	check("networkAcknowledgesBeforeGbaPoll",early);
	auto* host=reinterpret_cast<GBASIORFU*>(radios[0]->driver()); uint32_t event=0;
	check("parentWaitsForRadioAcknowledgements",!GBARFUPoll(host,&event)); pump();
	check("adapterAcknowledgesBeforeGbaReadsMailbox",GBARFUPoll(host,&event) && event==0x99660028);
	for (unsigned i=1;i<5;++i) {
		auto received=radios[i]->diagnosticCommand(0x26);
		check("everyChildReceivesParentPayload",received.size()==3 && received[1]==4 && received[2]==0x12345678);
	}
	pump();
	auto replies=radios[0]->diagnosticCommand(0x26);
	bool all=replies.size()==6;
	for (unsigned i=1;all && i<5;++i) all &= replies[int(i+1)]==0xaabb0000+i;
	check("fourChildPayloadsReachParent",all);
	// Replies from separate clocked exchanges cannot overwrite an unread reply.
	for (unsigned round=0;round<2;++round) {
		for (unsigned i=1;i<5;++i) radios[i]->diagnosticCommand(0x24,{4U<<(8+(i-1)*5),0xabc00000+round*16+i});
		radios[0]->diagnosticCommand(round?0x25:0x24,{4,0x12340000+round});pump();
		for (unsigned i=1;i<5;++i) radios[i]->diagnosticCommand(0x26);pump();
	}
	for (unsigned round=0;round<2;++round) {
		auto queued=radios[0]->diagnosticCommand(0x26);bool ordered=queued.size()==6;
		for (unsigned i=1;ordered && i<5;++i) ordered &= queued[int(i+1)]==0xabc00000+round*16+i;
		check("parentUnreadRepliesPreserveEveryChildSequence",ordered);
	}
	// The SDK can upload two child sends in one video frame, including a
	// meaningful block packet followed by an empty game packet. Keep both.
	for (unsigned i=1;i<5;++i) {
		radios[i]->diagnosticCommand(0x25,{4U<<(8+(i-1)*5),0xdef00000+i});
		radios[i]->diagnosticCommand(0x25,{4U<<(8+(i-1)*5),0xdef00010+i});
	}
	for (unsigned round=0;round<2;++round) {
		radios[0]->diagnosticCommand(0x25,{4,0x56780000+round});pump();
		for (unsigned i=1;i<5;++i) radios[i]->diagnosticCommand(0x26);pump();
		auto received=radios[0]->diagnosticCommand(0x26);bool ordered=received.size()==6;
		for (unsigned i=1;ordered && i<5;++i) ordered &= received[int(i+1)]==0xdef00000+round*16+i;
		check("childWaitingSendsCannotOverwriteEachOther",ordered);
	}
	auto oldPackets=packets;
	for (unsigned n=0;n<1000;++n) for (unsigned i=0;i<5;++i) {
		radios[i]->diagnosticCommand(0x11);radios[i]->diagnosticCommand(0x13);radios[i]->diagnosticCommand(0x26);
	}
	check("statusAndEmptyReceiveNeedNoNetworkTrips",packets==oldPackets);
	// Two queued non-waiting parent sends cannot overwrite an unread mailbox.
	for(unsigned i=1;i<5;++i){radios[i]->diagnosticCommand(0x25,{0});radios[i]->diagnosticCommand(0x25,{0});}
	// Fill the four adapter-owned slots. The fifth packet is already on air;
	// only the sixth, still unsent, can be coalesced into the seventh.
	unsigned values[]={0x11111111,0x99999999,0xdeadbeef,0x22222222,0x55555555,0x66666666,0x77777777};
	for(auto value:values)radios[0]->diagnosticCommand(0x24,{4,value});pump();
	unsigned delivered[]={0x11111111,0x99999999,0xdeadbeef,0x22222222,0x55555555,0x77777777};
	for (unsigned round=0;round<6;++round) {
		for (unsigned i=1;i<5;++i) {
			auto received=radios[i]->diagnosticCommand(0x26);
			check("queuedPayloadsKeepOrder",received.size()==3 && received[2]==delivered[round]);
		}
		pump();radios[0]->diagnosticCommand(0x26);pump();
	}
	// A non-waiting broadcast followed by a waiting final packet is a barrier:
	// acknowledging the first must never complete the second (trade shutdown).
	for(unsigned i=1;i<5;++i){radios[i]->diagnosticCommand(0x25,{0});radios[i]->diagnosticCommand(0x25,{0});}
	radios[0]->diagnosticCommand(0x24,{4,0x33333333});
	radios[0]->diagnosticCommand(0x25,{4,0x44444444});
	check("waitingSendDoesNotUseOlderAcknowledgement",!GBARFUPoll(host,&event));
	pump();check("waitingSendCompletesAfterItsOwnAcknowledgements",GBARFUPoll(host,&event));
	for (unsigned i=1;i<5;++i) radios[i]->diagnosticCommand(0x26);
	pump();
	for (unsigned i=1;i<5;++i) {
		auto finalPacket=radios[i]->diagnosticCommand(0x26);
		check("acknowledgedFinalPacketRemainsReadable",finalPacket.size()==3 && finalPacket[2]==0x44444444);
	}
	pump();
	radios[0]->diagnosticCommand(0x26);
	for (auto& r:radios) r->membership(15);pump();
	check("departedChildReleasesSlot",radios[0]->diagnosticCommand(0x1a).size()==4);
	// A leave/rejoin must not disappear if the game is not polling its adapter.
	// After reconnecting, a replacement can start its frame counter at one.
	radios[1]->membership(30);radios[1]->membership(31);radios[1]->diagnosticPump();
	auto* child = reinterpret_cast<GBASIORFU*>(radios[1]->driver());
	check("idleLeaveRejoinDisconnectsOldRadio",!child->room->peers[1].connected);
	radios[0]->membership(31);pump();
	radios[1]->diagnosticCommand(0x1f,{hostId});pump();radios[1]->diagnosticCommand(0x21);pump();
	check("replacementCompletesNewHandshake",child->room->peers[1].connected);
	radios[1]->diagnosticCommand(0x25,{0});
	QJsonObject restarted{{"op","frame"},{"id",int(hostId)},{"target",ids[1]},{"session",session},{"to",1},{"slot",0},{"sequence",1},{"data",""}};
	auto framesBefore=radios[1]->diagnostics()["framesReceived"].toDouble();
	radios[1]->receive(0,restarted);radios[1]->diagnosticPump();
	check("rejoinedRadioCanRestartSequence",radios[1]->diagnostics()["running"].toBool() && radios[1]->diagnostics()["framesReceived"].toDouble()==framesBefore+1);
	radios[0]->diagnosticCommand(0x30,{1});pump();
	check("parentDisconnectPreservesAcknowledgedMailbox",child->room->peers[1].connected);
	radios[1]->diagnosticCommand(0x26);GBARFUAdvance(child,280896*2);radios[1]->diagnosticPump();
	check("linkLossFollowsMailboxDrain",!child->room->peers[1].connected);
	QJsonObject invalid{{"op","frame"},{"id",1},{"target",2},{"session",session},{"to",1},{"slot",0},{"sequence",1},{"data",QString::fromLatin1(QByteArray(88,'x').toBase64())}};
	check("oversizedPayloadRejected",!PokemonRadio::validPacket(invalid));invalid["data"]="";invalid["to"]=5;
	check("invalidRecipientRejected",!PokemonRadio::validPacket(invalid));invalid["to"]=1;invalid["sequence"]=-1;
	check("negativeSequenceRejected",!PokemonRadio::validPacket(invalid));
	for (auto& r:radios) check("radiosRemainHealthy",r->diagnostics()["running"].toBool());
	PokemonFieldSyncState playable{1,2,4,false,true},waiting{2,2,4,true,false};
	check("fieldBarrierAssistRequiresSameEpoch",PokemonGameSync::needsAssist(playable,waiting));waiting.epoch=5;
	check("futureBarrierNeverFabricated",!PokemonGameSync::needsAssist(playable,waiting));waiting.epoch=4;playable.profile=0;
	check("unrecognizedRomNeverReceivesAssist",!PokemonGameSync::needsAssist(playable,waiting));playable.profile=1;playable.playing=false;
	check("busyGameNeverReceivesAssist",!PokemonGameSync::needsAssist(playable,waiting));
	// A matching cartridge code and spoofed CRC are insufficient to enable
	// memory compatibility hooks on a different ROM.
	auto fake=std::make_unique<GBA>();std::vector<uint32_t> rom(0x1000000/4),ram(0x8000/4);
	fake->memory.rom=rom.data();fake->memory.romSize=0x1000000;fake->memory.iwram=ram.data();fake->romCrc32=0x84ee4776;
	auto* header=reinterpret_cast<unsigned char*>(rom.data());std::memcpy(header+0xac,"BPRE",4);header[0xbc]=1;
	PokemonGameSync guarded;check("romHashGuardRejectsSpoofedCrc",guarded.inspect(fake.get()).profile==0);
	results["ids"]=ids;results["packets"]=int(packets);results["passed"]=passed;
	QFile file(QCoreApplication::applicationDirPath()+"/pokemon-radio-test.json");if(file.open(QIODevice::WriteOnly))file.write(QJsonDocument(results).toJson());
	std::fprintf(stdout,"%s: Pokemon packet radio tests (%u network packets; 15000 local status/receive commands)\n",passed?"PASS":"FAIL",packets);
	return passed?0:1;
}
}
