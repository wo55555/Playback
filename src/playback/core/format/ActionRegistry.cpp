#include "playback/core/format/ActionRegistry.h"

#include <format>
#include <limits>
#include <stdexcept>
#include <utility>

namespace playback::core::action {

uint32_t ChunkActionTable::intern(std::string_view actionName) {
    if (actionName.empty()) {
        throw std::invalid_argument("ChunkActionTable::intern() called with empty action name");
    }
    if (auto const it = mNameToId.find(actionName); it != mNameToId.end()) {
        return it->second;
    }
    if (mNames.size() >= std::numeric_limits<uint32_t>::max()) {
        throw std::overflow_error("ChunkActionTable::intern() action table exceeds uint32_t capacity");
    }

    uint32_t const localId = static_cast<uint32_t>(mNames.size());
    mNames.emplace_back(actionName);
    mNameToId.emplace(mNames.back(), localId);
    return localId;
}

bool ChunkActionTable::reset(std::vector<std::string> names, std::string* error) {
    clear();
    if (names.size() > std::numeric_limits<uint32_t>::max()) {
        if (error != nullptr) {
            *error = "ChunkActionTable: action table exceeds uint32_t capacity";
        }
        return false;
    }
    mNames.reserve(names.size());
    mNameToId.reserve(names.size());

    for (std::string& actionName : names) {
        if (actionName.empty()) {
            clear();
            if (error != nullptr) {
                *error = "ChunkActionTable: action name cannot be empty";
            }
            return false;
        }
        if (mNameToId.contains(actionName)) {
            if (error != nullptr) {
                *error = std::format("ChunkActionTable: duplicate action name '{}'", actionName);
            }
            clear();
            return false;
        }
        uint32_t const localId = static_cast<uint32_t>(mNames.size());
        mNameToId.emplace(actionName, localId);
        mNames.push_back(std::move(actionName));
    }
    return true;
}

std::string_view ChunkActionTable::nameAt(uint32_t localId) const noexcept {
    if (localId >= mNames.size()) {
        return {};
    }
    return mNames[localId];
}

bool ChunkActionTable::contains(uint32_t localId) const noexcept { return localId < mNames.size(); }

void ChunkActionTable::clear() noexcept {
    mNames.clear();
    mNameToId.clear();
}

void IActionContext::fail(std::string error) { throw std::runtime_error(std::move(error)); }

BoundActionTable::BoundActionTable(std::vector<IActionHandler*> handlers) : mHandlers(std::move(handlers)) {}

bool BoundActionTable::hasHandler(uint32_t localId) const noexcept {
    return localId < mHandlers.size() && mHandlers[localId] != nullptr;
}

bool BoundActionTable::tryDispatch(uint32_t localId, IActionContext& context, format::ByteBuffer& data) const {
    if (!hasHandler(localId)) {
        return false;
    }
    mHandlers[localId]->handle(context, data);
    return true;
}

void BoundActionTable::dispatch(uint32_t localId, IActionContext& context, format::ByteBuffer& data) const {
    if (!hasHandler(localId)) {
        context.fail(
            std::format(
                "Unhandled chunk local action id {} ({})",
                localId,
                localId < mHandlers.size() ? "unregistered" : "out_of_range"
            )
        );
        return;
    }
    mHandlers[localId]->handle(context, data);
}

void BoundActionTable::clear() noexcept { mHandlers.clear(); }

bool ActionHandlerRegistry::registerHandler(std::unique_ptr<IActionHandler> handler) {
    if (!handler) {
        return false;
    }
    std::string_view const actionName = handler->name();
    if (actionName.empty() || mHandlers.contains(actionName)) {
        return false;
    }
    mHandlers.emplace(std::string(actionName), std::move(handler));
    return true;
}

IActionHandler* ActionHandlerRegistry::find(std::string_view actionName) const noexcept {
    auto const it = mHandlers.find(actionName);
    if (it == mHandlers.end()) {
        return nullptr;
    }
    return it->second.get();
}

BoundActionTable ActionHandlerRegistry::bindTable(std::span<std::string const> actionNames) const {
    std::vector<IActionHandler*> handlers;
    handlers.reserve(actionNames.size());
    for (std::string const& actionName : actionNames) {
        handlers.push_back(find(actionName));
    }
    return BoundActionTable(std::move(handlers));
}

void ActionHandlerRegistry::dispatch(
    std::string_view    actionName,
    IActionContext&     context,
    format::ByteBuffer& data
) const {
    auto* handler = find(actionName);
    if (handler == nullptr) {
        context.fail(std::format("Unknown action: {}", actionName));
        return;
    }
    handler->handle(context, data);
}

void ActionHandlerRegistry::resetAll() {
    for (auto& [actionName, handler] : mHandlers) {
        (void)actionName;
        if (handler != nullptr) {
            handler->onReset();
        }
    }
}

} // namespace playback::core::action
