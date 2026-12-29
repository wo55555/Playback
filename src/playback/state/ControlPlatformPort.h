#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::control {

struct HttpRequest {
    std::string                                        method;
    std::string                                        target;
    std::vector<std::pair<std::string, std::string>>   headers; // lowercased names
    std::string                                        body;
};

struct HttpResponse {
    int                                                status      = 200;
    std::string                                        reason      = "OK";
    std::string                                        contentType = "application/json; charset=utf-8";
    std::string                                        body;
    std::vector<std::pair<std::string, std::string>>   extraHeaders;
};

using HttpHandler = std::function<HttpResponse(HttpRequest const&)>;

class IControlHttpServer {
public:
    virtual ~IControlHttpServer() = default;
    virtual int  boundPort() const noexcept = 0;
    virtual void stop() = 0;
};

std::string generateControlTokenHex(std::size_t randomBytes = 24);
bool writeControlEndpointFile(std::filesystem::path const& path, std::string_view content, std::string& outError);
void removeControlEndpointFile(std::filesystem::path const& path) noexcept;
int  currentProcessId() noexcept;
std::string currentPlatformName() noexcept;
[[nodiscard]] std::optional<std::string> getEnvVar(char const* name);
// Implementations must reply 413 cleanly when Content-Length exceeds maxBodyBytes without buffering the body.
std::unique_ptr<IControlHttpServer> startLoopbackHttpServer(
    int         preferredPort,
    std::size_t maxBodyBytes,
    HttpHandler handler,
    std::string& outError
);

} // namespace playback::control
