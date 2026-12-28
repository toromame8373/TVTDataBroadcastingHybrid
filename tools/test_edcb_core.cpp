#include "../TVTDataBroadcastingHybrid/EdcbCore.h"
#include <cassert>
#include <cstdio>
int main() {
    using namespace edcbcore;
    // GET default reserve request: header cmd=2012, payload ver=5 + id
    auto getReq = BuildGetDefaultReserveRequest();
    assert(getReq.size() == 8 + 2 + 4);
    uint32_t param = 0, dataSize = 0;
    assert(ParseResponseHeader(getReq.data(), &param, &dataSize));
    assert(param == kCmdGetReserve2 && dataSize == 6);
    assert(getReq[8] == 5 && getReq[9] == 0);
    assert(getReq[10] == 0xFF && getReq[13] == 0x7F);
    // Reserve round-trip through ADD request payload
    Reserve r;
    r.title = L"夜のドラマ";
    r.startTime = StartKeyToSysTime(20261228210000ULL);
    r.durationSecond = 3600;
    r.stationName = L"テスト局";
    r.originalNetworkID = 0x7FE0; r.transportStreamID = 0x7FE0;
    r.serviceID = 1024; r.eventID = 12345;
    r.comment = L"概要";
    r.startTimeEpg = r.startTime;
    r.recSetting.recMode = 1; r.recSetting.priority = 2;
    r.recSetting.serviceMode = 0x11; r.recSetting.startMargine = -5;
    RecFileSetInfo folder; folder.recFolder = L"D:\\Rec"; folder.writePlugIn = L"Write_Default.dll";
    r.recSetting.recFolderList.push_back(folder);
    auto addReq = BuildAddReserveRequest(r);
    assert(ParseResponseHeader(addReq.data(), &param, &dataSize));
    assert(param == kCmdAddReserve2);
    assert(dataSize == addReq.size() - 8);
    // payload: ver WORD + vector intro (size, count=1) + reserve
    Reader rd(addReq.data() + 8, dataSize);
    assert(rd.U16() == kCmdVersion);
    auto list = rd.Vec<Reserve>([](Reader& rr) { return rr.ReserveData(kCmdVersion); });
    assert(rd.ok && list.size() == 1);
    assert(list[0].title == r.title && list[0].stationName == r.stationName);
    assert(list[0].durationSecond == 3600 && list[0].eventID == 12345);
    assert(list[0].originalNetworkID == 0x7FE0 && list[0].serviceID == 1024);
    assert(list[0].startTime.year == 2026 && list[0].startTime.hour == 21);
    assert(list[0].recSetting.priority == 2 && list[0].recSetting.startMargine == -5);
    assert(list[0].recSetting.recFolderList.size() == 1);
    assert(list[0].recSetting.recFolderList[0].recFolder == L"D:\\Rec");
    // response parse (ver + reserve), as GET_RESERVE2 returns
    Writer resp; resp.U16(kCmdVersion); resp.ReserveData(r, kCmdVersion);
    Reserve parsed;
    assert(ParseReserveResponse(resp.buf.data(), resp.buf.size(), &parsed));
    assert(parsed.title == r.title && parsed.reserveID == 0);
    // truncated data must fail, not crash
    assert(!ParseReserveResponse(resp.buf.data(), resp.buf.size() / 2, &parsed));
    // guards
    assert(CheckProgram(20261228210000ULL, 0, 20261228120000ULL) == GuardResult::kZeroDuration);
    assert(CheckProgram(20261228100000ULL, 3600, 20261228120000ULL) == GuardResult::kAlreadyEnded);
    assert(CheckProgram(20261228113000ULL, 3600, 20261228120000ULL) == GuardResult::kOk); // on air
    assert(CheckProgram(20261231235900ULL, 3600, 20261228120000ULL) == GuardResult::kOk);
    assert(StartKeyToSeconds(20270101000000ULL) - StartKeyToSeconds(20261231235900ULL) == 60);
    std::printf("all edcb core tests passed\n");
    return 0;
}
