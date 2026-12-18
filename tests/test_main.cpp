#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include "core/dv_types.h"
#include "core/config.h"
#include "core/dv_parser.h"
#include "core/dv_analyzer.h"
#include "core/avi_writer.h"
#include "core/avi_reader.h"
#include "core/scene_splitter.h"
#include "core/dv_simulator.h"
#include "core/capture_controller.h"
#include "core/google_photos.h"
#include "core/vhs_writer.h"
#include "core/vhs_capture.h"
#include "core/mcp_server.h"

#include <objbase.h>
#include <iostream>
#include <fstream>
#include <chrono>
#include <thread>
#include <cassert>

using namespace dv;

static int gFailures = 0;

#define EXPECT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[FAIL] " << msg << " (line " << __LINE__ << ")\n" << std::flush; \
            gFailures++; \
        } else { \
            std::cout << "[PASS] " << msg << "\n" << std::flush; \
        } \
    } while (0)

static std::wstring GetTempTestDir() {
    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"MiniDvTransfer_Tests";
    EnsureDirectoryExists(dir);
    return dir;
}

void TestDvParserAndPcmExtractor() {
    std::cout << "\n--- Test 1: DV Parser, PCM Audio Extractor & Preview Decoder ---\n";

    DvTimecode tc{ true, 1, 23, 45, 12, true };
    DvDateTime dt{ true, 2004, 7, 18, 14, 30, 5 };

    // NTSC DV SP with injected STA concealment + audio error samples
    auto ntscFrame = DvSimulatorBackend::SynthesizeDvFrame(
        0, false, TapeFormat::DV_SP, tc, dt, true, false, 18, 8, 0, AspectRatio::Ratio_16_9);
    EXPECT(ntscFrame.size() == kNtscDvFrameBytes, "NTSC DV frame is exactly 120,000 bytes");

    DvFrameMetadata m = DvParser::ParseFrame(ntscFrame.data(), ntscFrame.size(), 0);
    EXPECT(m.standard == VideoStandard::NTSC_525_60, "Detected NTSC 525/60 standard");
    EXPECT(m.format == TapeFormat::DV_SP, "Detected DV (SP) format");
    EXPECT(m.aspect == AspectRatio::Ratio_16_9, "Detected 16:9 widescreen aspect ratio");
    EXPECT(m.recStart == true, "Detected hardware REC_ST scene start flag");
    EXPECT(m.timecode.valid && m.timecode.ToString() == "01:23:45;12", "Parsed SMPTE drop-frame timecode 01:23:45;12");
    EXPECT(m.recDateTime.valid && m.recDateTime.ToDisplayString() == "2004-07-18 14:30:05", "Parsed MiniDV recording date/time");
    EXPECT(m.concealedVideoBlocks == 18, "Detected exact 18 STA concealed video blocks");
    EXPECT(!m.isBlank, "Frame is not blank");

    auto pcm = DvParser::ExtractPcmAudio(ntscFrame.data(), ntscFrame.size(), m, false);
    EXPECT(pcm.sampleRate == 48000 && pcm.channels == 2, "Extracted 48 kHz 2-ch PCM audio");
    EXPECT(pcm.errorSampleCount == 8, "Detected exact 8 audio concealment (0x8000) samples");
    EXPECT(pcm.peakDb[0] > -40.0f && pcm.peakDb[1] > -40.0f, "Live VU meter dBFS levels detected sine tone");

    auto preview = DvParser::DecodePreviewBgra(ntscFrame.data(), ntscFrame.size(), m, DeinterlaceMode::Blend);
    EXPECT(preview.width == 360 && preview.height == 240 && preview.bgra.size() == 360 * 240 * 4,
           "Built-in DV DC preview decoder produced 360x240 BGRA bitmap");

    // PAL DVCPRO50 4-channel audio test
    auto pal50 = DvSimulatorBackend::SynthesizeDvFrame(
        1, true, TapeFormat::DVCPRO50, { true, 0, 0, 1, 10, false }, dt, false, false, 0, 0, 1, AspectRatio::Ratio_4_3);
    EXPECT(pal50.size() == kPalDvcpro50FrameBytes, "PAL DVCPRO50 frame is exactly 288,000 bytes");
    DvFrameMetadata m50 = DvParser::ParseFrame(pal50.data(), pal50.size(), 1);
    EXPECT(m50.standard == VideoStandard::PAL_625_50, "Detected PAL 625/50 standard");
    EXPECT(m50.format == TapeFormat::DVCPRO50, "Detected DVCPRO50 format");
    EXPECT(m50.audio.channels == 4, "Detected 4-channel audio on DVCPRO50");
    auto pcm4 = DvParser::ExtractPcmAudio(pal50.data(), pal50.size(), m50, true);
    EXPECT(pcm4.channels == 4 && pcm4.numSamplesPerChannel == 1920, "Extracted 4-ch PAL 48kHz PCM (1920 samples/ch)");
}

void TestAviWriterReaderAndSplitter() {
    std::cout << "\n--- Test 2: OpenDML Type-2/Type-1 AVI Writer, Reader & Lossless Scene Splitter ---\n";

    std::wstring dir = GetTempTestDir();
    std::wstring type2Path = dir + L"\\test_master_type2.avi";
    std::wstring type1Path = dir + L"\\test_master_type1.avi";

    // Build 30 frames: 10 frames Scene 1 (2004-07-18), 5 blank frames, 15 frames Scene 2 (2004-12-25) with dropout
    std::vector<std::vector<uint8_t>> originalFrames;
    DvMediaWriter w2, w1;
    DvDateTime d1{ true, 2004, 7, 18, 14, 0, 0 };
    DvDateTime d2{ true, 2004, 12, 25, 9, 15, 0 };

    EXPECT(w2.Open(type2Path, ContainerFormat::AviType2, VideoStandard::NTSC_525_60, TapeFormat::DV_SP, 48000, 2, d1),
           "Opened OpenDML Type-2 AVI writer");
    EXPECT(w1.Open(type1Path, ContainerFormat::AviType1, VideoStandard::NTSC_525_60, TapeFormat::DV_SP, 48000, 2, d1),
           "Opened OpenDML Type-1 AVI writer");

    for (int i = 0; i < 30; ++i) {
        bool isBlank = (i >= 10 && i < 15);
        bool isScene2 = (i >= 15);
        bool recSt = (i == 0 || i == 15);
        int sta = (i == 20 || i == 21) ? 12 : 0;
        DvTimecode tc{ !isBlank, 0, 0, i / 30, i % 30, true };
        DvDateTime dt = isScene2 ? d2 : d1;
        dt.valid = !isBlank;

        auto frame = DvSimulatorBackend::SynthesizeDvFrame(
            i, false, TapeFormat::DV_SP, tc, dt, recSt, isBlank, sta, sta > 0 ? 4 : 0, isScene2 ? 1 : 0, AspectRatio::Ratio_4_3);
        DvFrameMetadata meta = DvParser::ParseFrame(frame.data(), frame.size(), i);
        ExtractedPcmAudio pcm = DvParser::ExtractPcmAudio(frame.data(), frame.size(), meta, false);

        w2.WriteDvFrame(frame.data(), frame.size(), &pcm);
        w1.WriteDvFrame(frame.data(), frame.size(), nullptr);
        originalFrames.push_back(std::move(frame));
    }

    EXPECT(w2.Close(true, d1), "Finalized Type-2 AVI and stamped MiniDV recording date");
    EXPECT(w1.Close(true, d1), "Finalized Type-1 AVI");

    // Verify Type-2 AVI bit-exact readback
    DvMediaReader r2;
    EXPECT(r2.Open(type2Path), "DvMediaReader opened Type-2 AVI");
    EXPECT(r2.SourceContainer() == ContainerFormat::AviType2, "Identified Type-2 AVI container");
    EXPECT(r2.TotalFrames() == 30, "Read back exact 30 frames from Type-2 AVI");

    std::vector<uint8_t> readBuf;
    bool bitExact = true;
    for (uint64_t i = 0; i < 30; ++i) {
        if (!r2.ReadFrame(i, readBuf) || readBuf != originalFrames[static_cast<size_t>(i)]) {
            bitExact = false;
            break;
        }
    }
    EXPECT(bitExact, "Every DV frame read from Type-2 AVI is 100% bit-for-bit identical");

    // Verify Type-1 AVI readback
    DvMediaReader r1;
    EXPECT(r1.Open(type1Path) && r1.SourceContainer() == ContainerFormat::AviType1 && r1.TotalFrames() == 30,
           "Type-1 AVI opened and verified with 30 frames");

    // Verify lossless Scene Splitting + DVRescue XML/JSON export
    CaptureConfig cfg;
    cfg.baseFilename = L"UnitTape";
    cfg.containerFormat = ContainerFormat::AviType2;
    cfg.discontinuityThresholdSec = 2;
    cfg.applyRecordingDateTimestamp = true;
    cfg.runErrorAnalysisReport = true;

    std::wstring splitDir = dir + L"\\SplitTest";
    SplitResult sr = SceneSplitter::SplitMasterFile(type2Path, splitDir, cfg);
    EXPECT(sr.success, "Lossless SceneSplitter succeeded");
    EXPECT(sr.report.scenes.size() == 2, "Detected exact 2 recorded scenes across blank tape gap");
    EXPECT(sr.report.blankFrames == 5, "Counted exact 5 blank frames");
    EXPECT(sr.report.errorFrames == 2, "Detected exact 2 dropout error frames");
    EXPECT(sr.createdFiles.size() == 2, "Created 2 lossless scene AVI clips");
    EXPECT(GetFileAttributesW(sr.xmlReportPath.c_str()) != INVALID_FILE_ATTRIBUTES, "Exported DVRescue XML report");
    EXPECT(GetFileAttributesW(sr.jsonReportPath.c_str()) != INVALID_FILE_ATTRIBUTES, "Exported JSON health report");

    // Verify RIFF ICRD & IDIT backfill when tape starts with blank leader (Open with invalid DvDateTime, Close with d1)
    std::wstring blankLeaderPath = dir + L"\\test_blank_leader_backfill.avi";
    DvMediaWriter wb;
    EXPECT(wb.Open(blankLeaderPath, ContainerFormat::AviType2, VideoStandard::NTSC_525_60, TapeFormat::DV_SP, 48000, 2, DvDateTime{}),
           "Opened Type-2 AVI with blank/invalid initial recording date");
    {
        auto blankFrame = DvSimulatorBackend::SynthesizeDvFrame(
            0, false, TapeFormat::DV_SP, DvTimecode{}, DvDateTime{}, false, true, 0, 0, 0, AspectRatio::Ratio_4_3);
        auto recFrame = DvSimulatorBackend::SynthesizeDvFrame(
            1, false, TapeFormat::DV_SP, { true, 0, 0, 0, 1, true }, d1, true, false, 0, 0, 0, AspectRatio::Ratio_4_3);
        DvFrameMetadata mRec = DvParser::ParseFrame(recFrame.data(), recFrame.size(), 1);
        ExtractedPcmAudio pRec = DvParser::ExtractPcmAudio(recFrame.data(), recFrame.size(), mRec, false);
        wb.WriteDvFrame(blankFrame.data(), blankFrame.size(), nullptr);
        wb.WriteDvFrame(recFrame.data(), recFrame.size(), &pRec);
    }
    EXPECT(wb.Close(true, d1), "Closed blank-leader AVI and backfilled recording date");

    {
        std::ifstream hf(blankLeaderPath, std::ios::binary);
        std::string hdrBytes(8192, '\0');
        hf.read(&hdrBytes[0], static_cast<std::streamsize>(hdrBytes.size()));
        hdrBytes.resize(static_cast<size_t>(hf.gcount()));

        auto findChunk = [&](const char* fourcc, size_t payloadLen) -> std::string {
            size_t pos = hdrBytes.find(fourcc);
            if (pos == std::string::npos || pos + 8 + payloadLen > hdrBytes.size()) return {};
            return hdrBytes.substr(pos + 8, payloadLen);
        };

        std::string icrdVal = findChunk("ICRD", 20);
        std::string iditVal = findChunk("IDIT", 26);
        EXPECT(icrdVal.rfind("2004-07-18 14:00:00", 0) == 0,
               "RIFF INFO ICRD chunk backfilled to 2004-07-18 14:00:00");
        EXPECT(iditVal.rfind("Sun Jul 18 14:00:00 2004\n", 0) == 0,
               "RIFF IDIT chunk backfilled to Sun Jul 18 14:00:00 2004\\n");

        HANDLE hAttr = CreateFileW(blankLeaderPath.c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        FILETIME ftCreate{}, ftWrite{}, ftExpected{};
        bool timeMatch = false;
        if (hAttr != INVALID_HANDLE_VALUE && GetFileTime(hAttr, &ftCreate, nullptr, &ftWrite) && d1.ToFileTime(ftExpected)) {
            timeMatch = (CompareFileTime(&ftCreate, &ftExpected) == 0) &&
                        (CompareFileTime(&ftWrite, &ftExpected) == 0);
        }
        if (hAttr != INVALID_HANDLE_VALUE) CloseHandle(hAttr);
        EXPECT(timeMatch, "Windows file CreationTime and LastWriteTime match 2004-07-18 14:00:00");
    }
}

void TestCleanFilenameFormatting() {
    std::cout << "\n--- Test 3: Clean Filename Templates (No WinDV Extra Dots) ---\n";
    CaptureConfig cfg;
    cfg.baseFilename = L"Summer2004.";
    cfg.filenameTemplate = L"{base}_{date}_{time}";
    DvDateTime dt{ true, 2004, 7, 18, 14, 30, 5 };

    std::wstring clip = cfg.FormatOutputFilename(dt, 1, false, ContainerFormat::AviType2);
    EXPECT(clip == L"Summer2004_2004-07-18_14-30-05.avi", "Clean clip filename without legacy WinDV dots");

    std::wstring master = cfg.FormatOutputFilename(dt, 1, true, ContainerFormat::AviType2);
    EXPECT(master == L"Summer2004_MASTER_2004-07-18.avi", "Clean preservation master filename");
}

void TestEndToEndOneClickAndRecordToDv() {
    std::cout << "\n--- Test 4: End-to-End 1-Click Preservation & Record-to-DV ---\n";

    CaptureController ctrl;
    auto devs = ctrl.RefreshDevices();
    EXPECT(!devs.empty(), "Device enumeration succeeded (includes Virtual MiniDV Simulator)");

    std::wstring simId;
    for (const auto& d : devs) {
        if (d.isSimulator) simId = d.id;
    }
    EXPECT(!simId.empty() && ctrl.SelectDevice(simId), "Connected to Virtual MiniDV Camcorder Simulator");

    std::wstring testOut = GetTempTestDir() + L"\\OneClickRun";
    ctrl.Config().outputFolder = testOut;
    ctrl.Config().baseFilename = L"DemoTape";
    ctrl.Config().createTapeSubfolder = true;
    ctrl.Config().containerFormat = ContainerFormat::AviType2;
    ctrl.Config().simulatorPal = false;
    ctrl.Config().simulatorDurationSec = 6; // Fast 6-second 3-scene virtual tape (180 frames)
    ctrl.Config().autoRewindBeforeCapture = true;
    ctrl.Config().signalLockProbeBeforeCapture = true;
    ctrl.Config().rideThroughBlankTape = true;
    ctrl.Config().autoSplitScenesAfterMaster = true;
    ctrl.Config().runErrorAnalysisReport = true;
    ctrl.Config().autoRewindOnComplete = true;
    ctrl.ApplySimulatorSettings();

    auto checks = ctrl.RunPreFlightChecks();
    bool allPass = !checks.empty();
    for (const auto& c : checks) {
        if (c.status == PreFlightItem::Status::Fail) allPass = false;
    }
    EXPECT(allPass, "All 1-Click Pre-Flight checks passed");

    // Advance tape midway into Scene 2 first to verify 1-Click Preservation rewinds all the way to BOT
    ctrl.DeckFastForward();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    ctrl.DeckStop();
    EXPECT(!ctrl.PollDeckStatus().atBeginningOfTape, "Simulator tape advanced away from BOT before 1-Click Preservation");

    EXPECT(ctrl.StartOneClickPreservation(), "Launched 1-Click Automated Tape Preservation");

    // Wait up to 30 seconds for full 8-stage workflow to finish
    auto t0 = std::chrono::steady_clock::now();
    while (ctrl.IsBusy()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > 30.0) {
            ctrl.StopActiveWorkflow();
            break;
        }
    }

    auto stats = ctrl.GetStatsSnapshot();
    auto report = ctrl.GetLatestReportSnapshot();
    EXPECT(stats.stage == OneClickStage::Completed, "1-Click Preservation reached Completed stage");
    EXPECT(stats.capturedFrames >= 160, "Captured full virtual tape continuously through blank section to EOT");
    EXPECT(stats.droppedFrames == 0, "Zero dropped frames through RAM Ring Buffer");
    EXPECT(report.scenes.size() == 3, "Post-capture analyzer detected all 3 scenes on the virtual tape");
    EXPECT(report.blankFrames > 0, "Rode cleanly through blank tape gap without stopping prematurely");
    EXPECT(report.errorFrames > 0, "DVRescue analyzer caught simulated head-clog dropout frames");
    EXPECT(!report.sourceFile.empty() && GetFileAttributesW(report.sourceFile.c_str()) != INVALID_FILE_ATTRIBUTES,
           "Preservation Master AVI exists on disk");

    // Now test Classic WinDV bidirectional "Record to DV" using the Preservation Master!
    EXPECT(ctrl.StartRecordToDv(report.sourceFile), "Started bidirectional Record-to-DV transfer");
    t0 = std::chrono::steady_clock::now();
    while (ctrl.IsBusy()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() > 20.0) {
            ctrl.StopActiveWorkflow();
            break;
        }
    }
    auto txStats = ctrl.GetStatsSnapshot();
    EXPECT(txStats.stage == OneClickStage::Completed && txStats.capturedFrames == report.totalFrames,
           "Record-to-DV transmitted every master frame back to camcorder DV-In");
}

void TestGooglePhotosHelpers() {
    std::cout << "\n--- Test 5: Google Photos OAuth, DPAPI, PKCE, Album & Config Helpers ---\n";

    std::wstring dir = GetTempTestDir();
    std::wstring jsonPath = dir + L"\\test_client_secret.json";
    {
        std::ofstream jf(jsonPath, std::ios::out | std::ios::trunc);
        jf << "{\"installed\":{\"client_id\":\"12345-abc.apps.googleusercontent.com\","
              "\"project_id\":\"minidv-test\",\"client_secret\":\"GOCSPX-secret99\","
              "\"redirect_uris\":[\"http://localhost\"]}}";
    }
    std::wstring cid, csec, err;
    EXPECT(GooglePhotosClient::ImportClientSecretsJson(jsonPath, cid, csec, err),
           "Parsed Google Cloud Desktop OAuth client_secret.json");
    EXPECT(cid == L"12345-abc.apps.googleusercontent.com" && csec == L"GOCSPX-secret99",
           "Extracted exact client_id and client_secret");

    std::string secretToken = "1//0g_sample_refresh_token_xyz";
    std::string sealed = GooglePhotosClient::ProtectTokenToBase64(secretToken);
    EXPECT(!sealed.empty() && sealed != secretToken, "DPAPI encrypted token to base64");
    EXPECT(GooglePhotosClient::UnprotectTokenFromBase64(sealed) == secretToken,
           "DPAPI decrypted token round-trip matched original");

    std::string verifier, challenge;
    EXPECT(GooglePhotosClient::GeneratePkcePair(verifier, challenge), "Generated PKCE verifier & S256 challenge");
    EXPECT(verifier.size() >= 43 && challenge.size() == 43 && verifier != challenge,
           "PKCE verifier and S256 challenge have valid base64url lengths");

    DvDateTime janWinter{ true, 2005, 1, 15, 12, 0, 0 };
    std::string iso = GooglePhotosClient::FormatUtcIso8601(janWinter);
    EXPECT(iso.size() == 20 && iso.back() == 'Z' && iso.rfind("2005-01-", 0) == 0,
           "Formatted UTC ISO-8601 creation_time string");

    std::string batchWithAlbum = GooglePhotosClient::BuildBatchCreateJson(
        "ALBUM_ID_1", "TOK_123", "Clip \"1\".mp4", "MiniDV | 2004-07-18");
    EXPECT(batchWithAlbum.find("\"albumId\":\"ALBUM_ID_1\"") != std::string::npos &&
           batchWithAlbum.find("Clip \\\"1\\\".mp4") != std::string::npos &&
           batchWithAlbum.find("\"uploadToken\":\"TOK_123\"") != std::string::npos,
           "Built escaped batchCreate JSON with albumId");

    std::string batchNoAlbum = GooglePhotosClient::BuildBatchCreateJson("", "TOK_456", "Clip2.avi", "");
    EXPECT(batchNoAlbum.find("\"albumId\"") == std::string::npos &&
           batchNoAlbum.find("\"uploadToken\":\"TOK_456\"") != std::string::npos,
           "Built batchCreate JSON without albumId when uploading to library only");

    std::wstring cfgPath = dir + L"\\test_gp_settings.ini";
    CaptureConfig saveCfg;
    saveCfg.uploadScenesToGooglePhotos = true;
    saveCfg.googlePhotosCreateAlbum = true;
    saveCfg.googlePhotosAlbumName = L"Family Home Movies";
    saveCfg.googlePhotosTranscodeMp4 = false;
    saveCfg.googleClientId = cid;
    saveCfg.googleClientSecret = csec;
    EXPECT(saveCfg.Save(cfgPath), "Saved CaptureConfig with Google Photos & album settings");

    CaptureConfig loadCfg;
    EXPECT(loadCfg.Load(cfgPath), "Loaded CaptureConfig from disk");
    EXPECT(loadCfg.uploadScenesToGooglePhotos == true &&
           loadCfg.googlePhotosCreateAlbum == true &&
           loadCfg.googlePhotosAlbumName == L"Family Home Movies" &&
           loadCfg.googlePhotosTranscodeMp4 == false &&
           loadCfg.googleClientId == cid &&
           loadCfg.googleClientSecret == csec,
           "Round-tripped all Google Photos & album configuration fields");
}

void TestVhsCapturePipeline() {
    std::cout << "\n--- Test 6: VHS / Analog USB Capture (MP4 H.264/AAC, Lossless YUY2 AVI & Simulator) ---\n";

    std::wstring dir = GetTempTestDir() + L"\\VhsTest";
    EnsureDirectoryExists(dir);
    DvDateTime dt1996 = ParseManualDateString(L"1996-08-14");
    EXPECT(dt1996.valid && dt1996.year == 1996 && dt1996.month == 8 && dt1996.day == 14,
           "Parsed manual VHS recording date 1996-08-14");

    // 1. Test VhsMediaWriter MP4 (H.264/AAC via Media Foundation IMFSinkWriter)
    std::wstring mp4Path = dir + L"\\vhs_test.mp4";
    {
        VhsMediaWriter mw;
        std::wstring err;
        bool opened = mw.Open(mp4Path, VhsOutputFormat::Mp4H264, 720, 480, 30000, 1001,
                              VhsQualityPreset::Standard6Mbps, dt1996, err);
        EXPECT(opened, "Opened Media Foundation H.264/AAC MP4 writer");
        if (opened) {
            std::vector<uint8_t> bgra(720 * 480 * 4, 128);
            std::vector<int16_t> pcm(1600 * 2, 1000);
            for (int f = 0; f < 15; ++f) {
                int64_t ts = static_cast<int64_t>(f) * 333667LL;
                mw.WriteVideoFrame(bgra.data(), 720, 480, ts, 333667LL);
                mw.WriteAudioPcm(pcm.data(), 1600, ts);
            }
            EXPECT(mw.Close(true), "Finalized MP4 file and applied manual date timestamp");
        }
    }
    {
        std::ifstream f(mp4Path, std::ios::binary);
        std::string hdr(64, '\0');
        f.read(&hdr[0], 64);
        EXPECT(hdr.find("ftyp") != std::string::npos, "Generated valid MP4 container containing ftyp box");
    }
    {
        uint64_t qtSec = 0;
        uint64_t expectedQt = DvDateTimeToQuickTimeUtcSeconds(dt1996);
        EXPECT(ReadMp4CreationTimeQuickTimeUtc(mp4Path, qtSec) && qtSec > 0 && qtSec == expectedQt,
               "Embedded historical 1996-08-14 creation_time inside MP4 mvhd atom for Google Photos timeline");
    }

    // 2. Test VhsMediaWriter Lossless YUY2 AVI
    std::wstring aviPath = dir + L"\\vhs_yuy2.avi";
    {
        VhsMediaWriter aw;
        std::wstring err;
        EXPECT(aw.Open(aviPath, VhsOutputFormat::AviYuy2Lossless, 720, 480, 30000, 1001,
                       VhsQualityPreset::High10Mbps, dt1996, err),
               "Opened Lossless YUY2 OpenDML AVI writer");
        std::vector<uint8_t> bgra(720 * 480 * 4, 200);
        std::vector<int16_t> pcm(1600 * 2, 500);
        for (int f = 0; f < 10; ++f) {
            aw.WriteVideoFrame(bgra.data(), 720, 480, 0, 0);
            aw.WriteAudioPcm(pcm.data(), 1600, 0);
        }
        EXPECT(aw.Close(true), "Finalized Lossless YUY2 AVI with ICRD/IDIT metadata");
    }
    {
        std::ifstream f(aviPath, std::ios::binary);
        std::string hdr(8192, '\0');
        f.read(&hdr[0], 8192);
        EXPECT(hdr.find("YUY2") != std::string::npos &&
               hdr.find("1996-08-14") != std::string::npos &&
               hdr.find("Wed Aug 14") != std::string::npos,
               "YUY2 AVI header contains YUY2 FourCC, ICRD, and IDIT metadata");
    }

    // 3. Test VhsCaptureController end-to-end with Virtual VCR Simulator
    CaptureConfig cfg;
    cfg.outputFolder = dir;
    cfg.vhsTapeName = L"Birthday1996";
    cfg.vhsManualDate = L"1996-08-14";
    cfg.vhsOutputFormat = 0; // MP4
    cfg.vhsVideoStandard = 1; // NTSC 720x480
    cfg.vhsDeinterlace = true;
    cfg.vhsOverscanMask = true;
    cfg.vhsMonitorAudio = false;

    VhsCaptureController vhs(cfg);
    auto vDevs = vhs.VideoDevices();
    auto aDevs = vhs.AudioDevices();
    EXPECT(!vDevs.empty() && !aDevs.empty(), "Enumerated VHS video and audio devices (includes Virtual VCR)");

    std::wstring simVidId;
    for (const auto& d : vDevs) if (d.isSimulator) simVidId = d.id;
    EXPECT(!simVidId.empty() && vhs.SelectVideoDevice(simVidId), "Selected Virtual VCR Simulator");
    EXPECT(vhs.StartRecording(), "Started Virtual VCR MP4 recording");

    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    VhsStats st = vhs.GetStatsSnapshot();
    EXPECT(st.isRunning && st.capturedFrames > 0, "Captured frames live from Virtual VCR");
    EXPECT(st.peakDb[0] > -40.0f && st.peakDb[1] > -40.0f, "Captured live stereo audio VU levels");

    PreviewImage pv;
    uint64_t pVer = 0;
    EXPECT(vhs.CopyLatestPreview(pv, pVer) && pv.width == 720 && pv.height == 480,
           "VHS live preview produced 720x480 BGRA frame");

    cfg.vhsBrightness = -25;
    cfg.vhsContrast = -10;
    cfg.vhsSaturation = -35;
    vhs.ApplyLiveSettings();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    PreviewImage adjPv;
    EXPECT(vhs.CopyLatestPreview(adjPv, pVer) && adjPv.width == 720 && adjPv.height == 480,
           "Live VHS color adjustment produced adjusted preview frame");
    vhs.ResetPictureAdjustments();
    EXPECT(cfg.vhsBrightness == 0 && cfg.vhsContrast == 0 && cfg.vhsSaturation == 0,
           "ResetPictureAdjustments restored neutral defaults");

    vhs.StopRecording();
    VhsStats finalSt = vhs.GetStatsSnapshot();
    EXPECT(!finalSt.isRunning && !finalSt.activeOutputFile.empty() &&
           GetFileAttributesW(finalSt.activeOutputFile.c_str()) != INVALID_FILE_ATTRIBUTES,
           "VHS recording finalized cleanly on disk");

    // 4. Test CaptureConfig VHS scene-split persistence & live Virtual VCR scene-change auto-split
    {
        std::wstring vhsCfgPath = dir + L"\\test_vhs_settings.ini";
        CaptureConfig saveVhs;
        saveVhs.vhsAutoSplitScenes = true;
        saveVhs.vhsSceneSensitivity = 2;
        saveVhs.vhsSceneMinSeconds = 15;
        saveVhs.vhsColorRange = 1;
        saveVhs.vhsBrightness = -15;
        saveVhs.vhsContrast = -10;
        saveVhs.vhsSaturation = -20;
        EXPECT(saveVhs.Save(vhsCfgPath), "Saved CaptureConfig with VHS scene-split & picture settings");

        CaptureConfig loadVhs;
        EXPECT(loadVhs.Load(vhsCfgPath) &&
               loadVhs.vhsAutoSplitScenes == true &&
               loadVhs.vhsSceneSensitivity == 2 &&
               loadVhs.vhsSceneMinSeconds == 15 &&
               loadVhs.vhsColorRange == 1 &&
               loadVhs.vhsBrightness == -15 &&
               loadVhs.vhsContrast == -10 &&
               loadVhs.vhsSaturation == -20,
               "Round-tripped VHS scene-split & picture configuration fields");
    }

    {
        CaptureConfig splitCfg;
        splitCfg.outputFolder = dir;
        splitCfg.vhsTapeName = L"Summer1997";
        splitCfg.vhsManualDate = L"1997-07-04 10:00:00";
        splitCfg.vhsOutputFormat = 0; // MP4
        splitCfg.vhsVideoStandard = 1; // NTSC 720x480
        splitCfg.vhsDeinterlace = true;
        splitCfg.vhsOverscanMask = true;
        splitCfg.vhsMonitorAudio = false;
        splitCfg.vhsAutoSplitScenes = true;
        splitCfg.vhsSceneSensitivity = 1; // Medium
        splitCfg.vhsSceneMinSeconds = 2;  // Virtual VCR transitions scene at t=3.0s

        VhsCaptureController splitVhs(splitCfg);
        std::wstring simId;
        for (const auto& d : splitVhs.VideoDevices()) if (d.isSimulator) simId = d.id;
        EXPECT(!simId.empty() && splitVhs.SelectVideoDevice(simId), "Selected Virtual VCR for scene-split test");
        EXPECT(splitVhs.StartRecording(), "Started Virtual VCR capture with auto-split enabled");

        // Record ~4.3s so simulator crosses t=3.0s transition (sunset -> ocean) + 2 confirm frames
        auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < 4.3) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        splitVhs.StopRecording();

        auto clips = splitVhs.CompletedSceneFiles();
        EXPECT(clips.size() >= 2, "Auto-split created multiple MP4 scene clips across scene change");
        if (clips.size() >= 2) {
            uint64_t qt1 = 0, qt2 = 0;
            bool ok1 = ReadMp4CreationTimeQuickTimeUtc(clips[0], qt1);
            bool ok2 = ReadMp4CreationTimeQuickTimeUtc(clips[1], qt2);
            DvDateTime dtBase = ParseManualDateString(L"1997-07-04 10:00:00");
            uint64_t expectedBase = DvDateTimeToQuickTimeUtcSeconds(dtBase);
            EXPECT(ok1 && ok2 && qt1 == expectedBase && qt2 > qt1,
                   "Split MP4 clips contain chronologically offset 1997-07-04 timestamps");
        }
    }
}

static std::string SendLoopbackHttp(int port, const std::string& method, const std::string& path, const std::string& body) {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) {
        WSACleanup();
        return {};
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<u_short>(port));

    if (connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        closesocket(s);
        WSACleanup();
        return {};
    }

    std::string req = method + " " + path + " HTTP/1.1\r\n"
        "Host: 127.0.0.1:" + std::to_string(port) + "\r\n"
        "Content-Type: application/json\r\n"
        "Accept: application/json\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    send(s, req.data(), static_cast<int>(req.size()), 0);

    std::string resp;
    char buf[8192];
    int n = 0;
    while ((n = recv(s, buf, sizeof(buf), 0)) > 0) {
        resp.append(buf, static_cast<size_t>(n));
    }
    closesocket(s);
    WSACleanup();
    return resp;
}

void TestEmbeddedMcpServer() {
    std::cout << "\n--- Test 7: Embedded MCP Server (Streamable HTTP, PNG Screenshot & Live Color Control) ---\n";

    std::wstring dir = GetTempTestDir() + L"\\McpTest";
    EnsureDirectoryExists(dir);

    CaptureController dv;
    dv.Config().outputFolder = dir;
    dv.Config().vhsMonitorAudio = false;
    dv.Config().vhsDeinterlace = true;
    dv.Config().vhsOverscanMask = true;

    VhsCaptureController vhs(dv.Config());
    std::wstring simId;
    for (const auto& d : vhs.VideoDevices()) if (d.isSimulator) simId = d.id;
    EXPECT(!simId.empty() && vhs.SelectVideoDevice(simId), "Selected Virtual VCR for MCP test");
    EXPECT(vhs.StartMonitor(), "Started Virtual VCR live preview for MCP test");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));

    constexpr int kTestPort = 47399;
    McpServer mcp(dv, vhs, []() { return CaptureMode::VhsCapture; }, []() {});
    EXPECT(mcp.Start(kTestPort) && mcp.IsRunning(), "Started embedded MCP server on 127.0.0.1:47399");

    std::string health = SendLoopbackHttp(kTestPort, "GET", "/health", "");
    EXPECT(health.find("200 OK") != std::string::npos && health.find("\"status\":\"ok\"") != std::string::npos,
           "GET /health returned 200 OK");

    std::string initResp = SendLoopbackHttp(kTestPort, "POST", "/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\",\"capabilities\":{},\"clientInfo\":{\"name\":\"test\",\"version\":\"1.0\"}}}");
    EXPECT(initResp.find("200 OK") != std::string::npos && initResp.find("\"minidv-transfer\"") != std::string::npos,
           "MCP initialize returned Streamable HTTP serverInfo");

    std::string listResp = SendLoopbackHttp(kTestPort, "POST", "/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\",\"params\":{}}");
    EXPECT(listResp.find("get_video_screenshot") != std::string::npos &&
           listResp.find("adjust_vhs_picture") != std::string::npos &&
           listResp.find("get_app_status") != std::string::npos &&
           listResp.find("set_vhs_settings") != std::string::npos &&
           listResp.find("list_vhs_devices") != std::string::npos,
           "MCP tools/list exposes all 5 video & picture tools");

    std::wstring pngPathW = dir + L"\\mcp_shot.png";
    int pngLen = WideCharToMultiByte(CP_UTF8, 0, pngPathW.c_str(), static_cast<int>(pngPathW.size()), nullptr, 0, nullptr, nullptr);
    std::string pngPathUtf8(pngLen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, pngPathW.c_str(), static_cast<int>(pngPathW.size()), &pngPathUtf8[0], pngLen, nullptr, nullptr);
    std::string escPath;
    for (char c : pngPathUtf8) {
        if (c == '\\') escPath += "\\\\";
        else escPath.push_back(c);
    }

    std::string shotResp = SendLoopbackHttp(kTestPort, "POST", "/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"get_video_screenshot\",\"arguments\":{\"source\":\"vhs\",\"save_path\":\"" + escPath + "\"}}}");
    EXPECT(shotResp.find("\"isError\":false") != std::string::npos &&
           shotResp.find("\"mimeType\":\"image/png\"") != std::string::npos &&
           shotResp.find("avgLuma") != std::string::npos,
           "MCP get_video_screenshot returned PNG image and signal analytics");

    {
        std::ifstream pf(pngPathW, std::ios::binary);
        uint8_t sig[8]{};
        pf.read(reinterpret_cast<char*>(sig), 8);
        EXPECT(sig[0] == 0x89 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G',
               "MCP get_video_screenshot saved a valid PNG file on disk");
    }

    std::string adjResp = SendLoopbackHttp(kTestPort, "POST", "/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"adjust_vhs_picture\",\"arguments\":{\"color_range\":\"limited\",\"brightness\":-25,\"contrast\":-10,\"saturation\":-30,\"hue\":10,\"save_config\":false}}}");
    EXPECT(adjResp.find("\"isError\":false") != std::string::npos &&
           dv.Config().vhsColorRange == 1 &&
           dv.Config().vhsBrightness == -25 &&
           dv.Config().vhsContrast == -10 &&
           dv.Config().vhsSaturation == -30 &&
           dv.Config().vhsHue == 10,
           "MCP adjust_vhs_picture updated range, brightness, contrast, saturation, and hue live");

    std::string rstResp = SendLoopbackHttp(kTestPort, "POST", "/mcp",
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"adjust_vhs_picture\",\"arguments\":{\"reset\":true,\"save_config\":false}}}");
    EXPECT(rstResp.find("\"isError\":false") != std::string::npos &&
           dv.Config().vhsBrightness == 0 &&
           dv.Config().vhsSaturation == 0 &&
           dv.Config().vhsHue == 0,
           "MCP adjust_vhs_picture reset=true restored neutral values");

    mcp.Stop();
    vhs.StopMonitor();
    EXPECT(!mcp.IsRunning(), "Stopped embedded MCP server cleanly");
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    TestDvParserAndPcmExtractor();
    TestAviWriterReaderAndSplitter();
    TestCleanFilenameFormatting();
    TestEndToEndOneClickAndRecordToDv();
    TestGooglePhotosHelpers();
    TestVhsCapturePipeline();
    TestEmbeddedMcpServer();

    CoUninitialize();

    std::cout << "\n========================================\n";
    if (gFailures == 0) {
        std::cout << "ALL TESTS PASSED!\n";
        return 0;
    } else {
        std::cout << gFailures << " TEST(S) FAILED!\n";
        return 1;
    }
}
