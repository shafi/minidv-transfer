#pragma once

#include "dv_types.h"
#include "vhs_types.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace dv {

class CaptureController;
class VhsCaptureController;

struct FrameSignalStats {
    int width = 0;
    int height = 0;
    double avgLuma = 0.0;          // 0..255
    double p05Luma = 0.0;          // 5th percentile luma
    double p95Luma = 0.0;          // 95th percentile luma
    double clippedWhitePct = 0.0;  // % pixels with luma >= 250
    double crushedBlackPct = 0.0;  // % pixels with luma <= 8
    double avgSaturation = 0.0;    // 0..1 HSV saturation
    double oversaturatedPct = 0.0; // % pixels with S >= 0.85 and V >= 0.25
    double avgR = 0.0;
    double avgG = 0.0;
    double avgB = 0.0;
};

// Encodes top-down 32bpp BGRA image bytes into a PNG byte buffer via WIC (requires COM initialized).
bool EncodeBgraToPng(const uint8_t* bgra, int width, int height, std::vector<uint8_t>& outPng);

// Computes objective brightness, clipping, contrast, and saturation statistics on inner 85% of frame.
FrameSignalStats AnalyzeBgraSignal(const uint8_t* bgra, int width, int height);

// Built-in loopback Streamable HTTP MCP Server (2025-03-26) for AI screenshot inspection
// and live VHS / analog picture calibration (color range, brightness, contrast, saturation, hue).
class McpServer {
public:
    McpServer(
        CaptureController& dvController,
        VhsCaptureController& vhsController,
        std::function<CaptureMode()> getActiveTab,
        std::function<void()> onUiChanged);
    ~McpServer();

    McpServer(const McpServer&) = delete;
    McpServer& operator=(const McpServer&) = delete;

    bool Start(int port = 47394);
    void Stop();

    bool IsRunning() const { return running_.load(); }
    int Port() const { return port_.load(); }
    std::wstring EndpointUrl() const;

private:
    void ServerLoop();
    void HandleClientSocket(uintptr_t clientSock);
    std::string HandleMcpJsonRpc(const std::string& body, int& outHttpCode, bool& outEmptyBody);

    std::string BuildToolsListResult() const;
    std::string ExecuteToolCall(const std::string& toolName, const std::string& argsJson, bool& outIsError);

    std::string BuildAppStatusJson() const;
    std::string CaptureSignalAndSettingsJson(const FrameSignalStats* st, const char* sourceName, const std::string& savedPath) const;

    CaptureController& dvController_;
    VhsCaptureController& vhsController_;
    std::function<CaptureMode()> getActiveTab_;
    std::function<void()> onUiChanged_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> stopRequested_{ false };
    std::atomic<int> port_{ 47394 };
    uintptr_t listenSock_ = ~uintptr_t(0);
    std::thread serverThread_;
};

} // namespace dv
