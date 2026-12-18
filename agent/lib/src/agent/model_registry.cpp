#include "agentxx/agent/model_registry.h"

#include "agentxx/protocol/anthropic_provider.h"
#include "agentxx/protocol/openai_provider.h"
#include "utilxx_base/container_util.h"

namespace agentxx {
namespace agent {

void ModelProviderRegistry::registerModel(std::string_view name, const ModelConfig& config) {
    utilxx_base::insertOrAssignHeterogeneous(models_, name, config);
    // 异构查找删除失效缓存, 免除 string_view→string 拷贝 (libc++ 无异构 erase)
    utilxx_base::eraseHeterogeneous(providerCache_, name);
    if (defaultName_.empty()) {
        defaultName_ = name;
    }
}

bool ModelProviderRegistry::removeModel(std::string_view name) {
    if (false == models_.contains(name)) {
        return false;
    }
    utilxx_base::eraseHeterogeneous(models_, name);
    utilxx_base::eraseHeterogeneous(providerCache_, name);
    if (defaultName_ == name) {
        if (!models_.empty()) {
            defaultName_ = models_.begin()->first;
        } else {
            defaultName_.clear();
        }
    }
    return true;
}

bool ModelProviderRegistry::setDefaultModel(std::string_view name) {
    if (false == models_.contains(name)) {
        return false;
    }
    defaultName_ = std::string{name};
    return true;
}

std::string ModelProviderRegistry::getDefaultModelName() const {
    return defaultName_;
}

std::string ModelProviderRegistry::resolveModelName(std::string_view name) const {
    if (false == name.empty() && models_.contains(name)) {
        return std::string{name};
    }
    return defaultName_;
}

const ModelConfig& ModelProviderRegistry::getModelConfig(std::string_view name) const {
    auto effective = (false == name.empty() && models_.contains(name)) ? name : defaultName_;
    auto it        = models_.find(effective);
    if (it == models_.end()) {
        return ModelConfig::defaultModelConfig;
    }
    return it->second;
}

std::shared_ptr<neograph::Provider> ModelProviderRegistry::createProvider(const ModelConfig& mc) {
    if (mc.type == "anthropic") {
        return agentxx::protocol::AnthropicProvider::create_shared(mc);
    }
    if (mc.type == "openai-responses") {
        // 通用 OpenAI Responses API (/responses): 与 codex 一样复用 OpenAIProvider
        return agentxx::protocol::OpenAIProvider::create_shared(mc);
    }
    return agentxx::protocol::OpenAIProvider::create_shared(mc);
}

std::shared_ptr<neograph::Provider> ModelProviderRegistry::getProvider(std::string_view name) {
    std::string_view effective
        = (false == name.empty() && models_.contains(name)) ? name : defaultName_;
    auto cfgIt = models_.find(effective);
    if (cfgIt == models_.end()) {
        return nullptr;
    }
    auto cacheIt = providerCache_.find(effective);
    if (cacheIt != providerCache_.end()) {
        return cacheIt->second;
    }
    auto provider = createProvider(cfgIt->second);
    utilxx_base::insertHeterogeneous(providerCache_, std::string{effective}, provider);
    return provider;
}

void ModelProviderRegistry::setProvider(
    std::string_view                    name,
    std::shared_ptr<neograph::Provider> provider
) {
    // 未注册的模型名也允许注入 (注入后 getProvider 可直接命中缓存;
    // 但 getModelConfig 仍取默认配置, 调用方需自行保证一致性)
    utilxx_base::insertOrAssignHeterogeneous(providerCache_, name, std::move(provider));
}

std::shared_ptr<neograph::Provider>
    ModelProviderRegistry::cachedProvider(std::string_view name) const {
    auto it = providerCache_.find(name);
    return it == providerCache_.end() ? nullptr : it->second;
}

void ModelProviderRegistry::takeProviderCacheFrom(ModelProviderRegistry& other) {
    for (auto& [name, provider] : other.providerCache_) {
        if (provider) {
            utilxx_base::insertOrAssignHeterogeneous(providerCache_, name, provider);
        }
    }
    other.providerCache_.clear();
}

std::vector<std::string> ModelProviderRegistry::listModelNames() const {
    std::vector<std::string> names;
    names.reserve(models_.size());
    for (const auto& kv : models_) {
        names.push_back(kv.first);
    }
    return names;
}

bool ModelProviderRegistry::hasModel(std::string_view name) const {
    return models_.contains(name);
}

size_t ModelProviderRegistry::size() const {
    return models_.size();
}

} // namespace agent
} // namespace agentxx
