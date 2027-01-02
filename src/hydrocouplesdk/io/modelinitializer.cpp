// SPDX-License-Identifier: MIT
// Copyright (c) 2014-2026 Caleb Buahin

#include "stdafx.h"
#include "pathtext.h"
#include "hydrocouplesdk/io/modelinitializer.h"
#include "hydrocouplesdk/component/abstractmodelcomponent.h"
#include "hydrocouplesdk/component/resultsmodelcomponent.h"
#include "hydrocouplesdk/io/sidecar.h"
#include "hydrocouplesdk/io/uriresolver.h"
#include "hydrocouplesdk/data/abstractcomponentdataitem.h"
#include "hydrocouplesdk/data/bufferio.h"

#include <algorithm>
#include <fstream>
#include <sstream>

#ifdef HYDROCOUPLESDK_HAVE_YAML_CPP
#include <yaml-cpp/yaml.h>
#endif

namespace HydroCouple::SDK::IO {

namespace {

using AT = HydroCouple::IArgument::ArgumentInputType;

/*!
 * Finds an element by IIdentity::id() in a component collection.
 *
 * \param[in] items Collection to search; null entries are skipped.
 * \param[in] id    Identifier to match exactly.
 * \return The first matching element, or nullptr.
 */
template <typename T>
T *findById(const std::vector<T *> &items, const std::string &id)
{
    for (T *item : items)
        if (item && item->id() == id)
            return item;
    return nullptr;
}

#ifdef HYDROCOUPLESDK_HAVE_YAML_CPP
/*!
 * Converts a yaml-cpp node to the equivalent nlohmann::json value, so
 * argument implementations only ever see JSON.
 *
 * A quoted scalar, or one tagged !!str, becomes a string; any other
 * scalar the first of boolean, 64-bit integer, double or string that
 * decodes it. Sequences and maps convert recursively (map keys as
 * strings); null and undefined nodes become JSON null.
 *
 * \param[in] node The YAML node.
 * \return The equivalent JSON value.
 */
nlohmann::json yamlToJson(const YAML::Node &node)
{
    switch (node.Type())
    {
    case YAML::NodeType::Null:
        return nullptr;
    case YAML::NodeType::Scalar:
    {
        // yaml-cpp tags a quoted scalar "!" (non-specific) and a plain one
        // "?"; quoting, like !!str, is how a document says "string".
        if (node.Tag() == "!" || node.Tag() == "tag:yaml.org,2002:str")
            return node.as<std::string>();
        // Otherwise try the narrowest faithful representation.
        if (bool b; YAML::convert<bool>::decode(node, b))
            return b;
        if (int64_t i; YAML::convert<int64_t>::decode(node, i))
            return i;
        if (double d; YAML::convert<double>::decode(node, d))
            return d;
        return node.as<std::string>();
    }
    case YAML::NodeType::Sequence:
    {
        auto array = nlohmann::json::array();
        for (const auto &child : node)
            array.push_back(yamlToJson(child));
        return array;
    }
    case YAML::NodeType::Map:
    {
        auto object = nlohmann::json::object();
        for (const auto &pair : node)
            object[pair.first.as<std::string>()] = yamlToJson(pair.second);
        return object;
    }
    default:
        return nullptr;
    }
}
#endif

/*!
 * Read-only IComponentDataItem over sidecar bytes. Passing it to
 * IArgument::initialize(const IComponentDataItem&) lets every argument
 * implementation resize and bulk-copy through the typed data plane —
 * sidecar payloads never touch a JSON DOM.
 *
 * The item has the id "sidecar", no dimensions, value definition or
 * component; its shape and kind are the reference's.
 */
class SidecarSourceItem final
    : public HydroCouple::SDK::AbstractComponentDataItem
{
public:
    /*!
     * \brief Wraps the bytes of one sidecar file.
     *
     * \param[in] ref   Parsed reference supplying kind and shape.
     * \param[in] bytes File contents, already checked by
     *                  readSidecarBytes() to hold kind times shape bytes.
     */
    SidecarSourceItem(SidecarRef ref, std::vector<std::byte> bytes)
        : AbstractComponentDataItem("sidecar", {}, nullptr, nullptr),
          m_ref(std::move(ref)),
          m_bytes(std::move(bytes))
    {
    }

    //! The reference's row-major shape.
    [[nodiscard]] std::vector<int64_t> shape() const override
    {
        return m_ref.shape;
    }

    //! The reference's element kind.
    [[nodiscard]] DataKind dataKind() const override { return m_ref.kind; }

    /*!
     * \brief Copies a hyperslab of the sidecar values into \p destination.
     *
     * \return False for a kind outside the fixed-width kinds or when the
     *         hyperslab read fails (with \p message set when not null).
     */
    [[nodiscard]] bool getValuesInto(const BufferDescriptor &destination,
                                     std::span<const int64_t> start,
                                     std::span<const int64_t> count,
                                     std::string *message = nullptr)
        const override
    {
        switch (m_ref.kind)
        {
#define HC_SIDECAR_CASE(K, T)                                                \
    case DataKind::K:                                                        \
        return HydroCouple::SDK::detail::readHyperslab<T>(                   \
            reinterpret_cast<const T *>(m_bytes.data()), m_ref.shape,        \
            destination, start, count, message)
        HC_SIDECAR_CASE(Float64, double);
        HC_SIDECAR_CASE(Float32, float);
        HC_SIDECAR_CASE(Int64, int64_t);
        HC_SIDECAR_CASE(UInt64, uint64_t);
        HC_SIDECAR_CASE(Int32, int32_t);
        HC_SIDECAR_CASE(UInt32, uint32_t);
        HC_SIDECAR_CASE(Int16, int16_t);
        HC_SIDECAR_CASE(UInt16, uint16_t);
        HC_SIDECAR_CASE(Int8, int8_t);
        HC_SIDECAR_CASE(UInt8, uint8_t);
        HC_SIDECAR_CASE(Boolean, bool);
#undef HC_SIDECAR_CASE
        default:
            if (message) *message = "sidecar has an unsupported DataKind";
            return false;
        }
    }

    /*!
     * \brief Refused: a sidecar source is read-only.
     *
     * \return Always false, with "sidecar source items are read-only".
     */
    [[nodiscard]] bool setValuesFrom(const BufferDescriptor &,
                                     std::span<const int64_t>,
                                     std::span<const int64_t>,
                                     std::string *message = nullptr) override
    {
        if (message) *message = "sidecar source items are read-only";
        return false;
    }

private:
    SidecarRef             m_ref;   //!< Kind, shape and resolved path.
    std::vector<std::byte> m_bytes; //!< Owned native-endian value bytes.
};

} // namespace

void ModelInitializer::setSidecarDirectory(std::filesystem::path directory)
{
    m_sidecarDirectory = std::move(directory);
}

void ModelInitializer::setDocumentDirectory(std::filesystem::path directory)
{
    m_documentDirectory = directory.empty() ? directory
        : std::filesystem::absolute(directory).lexically_normal();
}

void ModelInitializer::setSidecarThresholdBytes(int64_t bytes)
{
    m_sidecarThresholdBytes = std::max<int64_t>(1, bytes);
}

ModelInitializer::ModelInitializer(ComponentResolver resolver)
    : m_resolver(std::move(resolver))
{
}

// Defined out of line so the header does not need the complete types behind
// the owned pointers.
ModelInitializer::ModelInitializer(ModelInitializer &&) noexcept = default;
ModelInitializer &ModelInitializer::operator=(
    ModelInitializer &&) noexcept = default;
ModelInitializer::~ModelInitializer() = default;

bool ModelInitializer::yamlSupported() noexcept
{
#ifdef HYDROCOUPLESDK_HAVE_YAML_CPP
    return true;
#else
    return false;
#endif
}

// ── Loading ───────────────────────────────────────────────────────────────

bool ModelInitializer::initializeFromFile(const std::filesystem::path &path,
                                          std::string &message)
{
    std::ifstream file(path);
    if (!file)
    {
        message = "Cannot open composition document: " + path.string();
        return false;
    }
    std::ostringstream text;
    text << file.rdbuf();
    m_documentDirectory = std::filesystem::absolute(path).parent_path();

    const auto extension = path.extension().string();
    if (extension == ".yaml" || extension == ".yml")
    {
#ifdef HYDROCOUPLESDK_HAVE_YAML_CPP
        try
        {
            const nlohmann::json document =
                yamlToJson(YAML::Load(text.str()));
            return initialize(document, message);
        }
        catch (const std::exception &e)
        {
            message = std::string("YAML parse error in ") + path.string() +
                      ": " + e.what();
            return false;
        }
#else
        message = "Composition document '" + path.string() +
                  "' is YAML, but this build has no yaml-cpp support. "
                  "Rebuild with the vcpkg manifest (yaml-cpp is a core "
                  "dependency) or provide the document as JSON.";
        return false;
#endif
    }
    return initializeFromJsonText(text.str(), message);
}

bool ModelInitializer::initializeFromJsonText(const std::string &text,
                                              std::string &message)
{
    try
    {
        return initialize(nlohmann::json::parse(text), message);
    }
    catch (const std::exception &e)
    {
        message = std::string("JSON parse error: ") + e.what();
        return false;
    }
}

bool ModelInitializer::initialize(const nlohmann::json &document,
                                  std::string &message)
{
    // Structural parse first, then semantics against live components —
    // nothing is applied until both pass.
    if (!CompositionSpec::parse(document, m_spec, message))
        return false;
    if (!validateSpec(m_spec, message))
        return false;
    if (!applyComponents(message))
        return false;
    return applyConnections(message);
}

const CompositionSpec &ModelInitializer::spec() const noexcept
{
    return m_spec;
}

const std::vector<std::unique_ptr<HydroCouple::IAdaptedOutput>> &
ModelInitializer::adaptedOutputs() const noexcept
{
    return m_adaptedOutputs;
}

const std::vector<std::unique_ptr<HydroCouple::IModelComponent>> &
ModelInitializer::openedComponents() const noexcept
{
    return m_opened;
}

HydroCouple::IModelComponent *ModelInitializer::component(
    const std::string &id) const
{
    for (const auto &opened : m_opened)
    {
        if (opened->id() == id)
            return opened.get();
    }
    return m_resolver ? m_resolver(id) : nullptr;
}

bool ModelInitializer::adopt(HydroCouple::IModelComponent &instance,
                             const std::string &id,
                             std::string &message) const
{
    if (instance.status() != HydroCouple::IModelComponent::ComponentStatus::Created)
        return true;
    if (instance.id() != id)
    {
        auto *sdk = dynamic_cast<AbstractModelComponent *>(&instance);
        std::string reason = "it does not take the id the document gives it";
        if (!sdk || !sdk->setInstanceId(id, reason))
        {
            message = "component '" + id + "': " + reason;
            return false;
        }
    }
    instance.setReferenceDirectory(m_documentDirectory.string());
    return true;
}

void ModelInitializer::disconnect()
{
    for (const auto &block : m_spec.components)
    {
        HydroCouple::IModelComponent *target = component(block.id);
        if (!target)
            continue;
        for (auto *input : target->inputs())
        {
            if (auto *multi = dynamic_cast<HydroCouple::IMultiInput *>(input))
            {
                for (auto *provider : multi->providers())
                    (void)provider->removeConsumer(input);
            }
            else if (auto *provider = input->provider())
                (void)provider->removeConsumer(input);
        }
    }
}

HydroCouple::IModelComponent *ModelInitializer::openRecordedComponent(
    const ComponentSpec &block, std::string &message)
{
    std::filesystem::path manifestPath = pathOfUtf8(block.resultsManifest);
    if (manifestPath.is_relative() && !m_documentDirectory.empty())
        manifestPath = m_documentDirectory / manifestPath;

    std::unique_ptr<HydroCouple::SDK::ResultsModelComponent> opened =
        HydroCouple::SDK::ResultsModelComponent::open(manifestPath, block.id,
                                                      message);
    if (!opened)
    {
        message = "Component \"" + block.id + "\" (execution mode \"open\"): " +
                  message;
        return nullptr;
    }

    HydroCouple::IModelComponent *raw = opened.get();
    m_opened.push_back(std::move(opened));
    return raw;
}

bool ModelInitializer::validateDocument(const nlohmann::json &document,
                                        std::string &message) const
{
    CompositionSpec spec;
    if (!CompositionSpec::parse(document, spec, message))
        return false;
    return validateSpec(spec, message);
}

// ── Validation (before anything is applied) ───────────────────────────────

bool ModelInitializer::validateSpec(const CompositionSpec &spec,
                                    std::string &message) const
{
    for (const ComponentSpec &block : spec.components)
    {
        HydroCouple::IModelComponent *component = m_resolver(block.id);
        if (!component)
        {
            // An "open" component needs no live instance: its values come
            // from a recorded run, which is exactly the case for an
            // analysis host that has no model libraries at all.
            if (block.mode == ExecutionMode::Open)
                continue;
            message = "Unknown component id \"" + block.id +
                      "\" — the resolver returned no instance for it";
            return false;
        }

        if (block.mode == ExecutionMode::Resume)
        {
            message = "Component \"" + block.id +
                      "\": execution mode \"resume\" is reserved and not yet "
                      "implemented (see ICheckpointableModelComponent)";
            return false;
        }

        for (const auto &[argId, payload] : block.arguments.items())
        {
            if (!findById(component->arguments(), argId))
            {
                message = "Component \"" + block.id + "\" has no argument \"" +
                          argId + "\"";
                return false;
            }
            (void)payload;
        }
    }

    int index = 0;
    for (const ConnectionSpec &link : spec.connections)
    {
        const std::string context = "connections[" + std::to_string(index) + "]";
        const ComponentSpec *fromBlock = spec.component(link.fromComponent);
        const ComponentSpec *toBlock   = spec.component(link.toComponent);
        HydroCouple::IModelComponent *source = m_resolver(link.fromComponent);
        HydroCouple::IModelComponent *target = m_resolver(link.toComponent);
        // Components opened from a recorded run are substituted during
        // apply, so their absence here is expected.
        const bool sourceDeferred =
            !source && fromBlock && fromBlock->mode == ExecutionMode::Open;
        const bool targetDeferred =
            !target && toBlock && toBlock->mode == ExecutionMode::Open;
        if ((!source && !sourceDeferred) || (!target && !targetDeferred))
        {
            message = context + ": unknown component id";
            return false;
        }
        if (sourceDeferred || targetDeferred)
        {
            ++index;
            continue;
        }

        // Exchange items exist only after a component initializes, so item
        // level checks are deferred to apply time; role and factory names
        // are checkable now for components already past Created.
        if (!link.role.empty())
        {
            HydroCouple::IInput *input =
                findById(target->inputs(), link.input);
            if (auto *multi =
                    dynamic_cast<HydroCouple::IMultiInput *>(input))
            {
                bool known = false;
                for (HydroCouple::IIdentity *label : multi->providerLabels())
                {
                    if (label && label->id() == link.role)
                    {
                        known = true;
                        break;
                    }
                }
                if (!known)
                {
                    message = context + ".to.role \"" + link.role +
                              "\" is not a provider role of input \"" +
                              link.input + "\"";
                    return false;
                }
            }
            else if (input)
            {
                message = context + ".to.role was given but input \"" +
                          link.input + "\" is not an IMultiInput";
                return false;
            }
        }
        ++index;
    }

    message.clear();
    return true;
}

// ── Application ───────────────────────────────────────────────────────────

void ModelInitializer::setProgressCallback(ProgressCallback callback)
{
    m_progress = std::move(callback);
}

void ModelInitializer::setAdapterFactoryResolver(AdapterFactoryResolver resolver)
{
    m_adapterFactoryResolver = std::move(resolver);
}

bool ModelInitializer::ensureProviderFinished(const std::string &providerId,
                                              const std::string &context,
                                              std::string &message)
{
    using Status = HydroCouple::IModelComponent::ComponentStatus;

    HydroCouple::IModelComponent *provider = component(providerId);
    if (!provider)
    {
        message = context + ": provider \"" + providerId +
                  "\" has no live instance";
        return false;
    }
    if (provider->status() == Status::Finished)
        return true;

    const std::vector<std::string> problems = provider->validate();
    if (!problems.empty())
    {
        message = context + ": provider \"" + providerId +
                  "\" failed validation:";
        for (const std::string &problem : problems)
            message += "\n  - " + problem;
        return false;
    }
    provider->prepare();

    // The cap turns a provider that never reports Done into a named error
    // instead of a hang; a legitimate provider run is bounded by its own
    // simulation clock.
    constexpr int kMaximumProviderSteps = 1'000'000;
    int steps = 0;
    while (provider->status() != Status::Done &&
           provider->status() != Status::Finished &&
           provider->status() != Status::Failed)
    {
        if (++steps > kMaximumProviderSteps)
        {
            message = context + ": provider \"" + providerId +
                      "\" did not report Done within " +
                      std::to_string(kMaximumProviderSteps) + " update steps";
            return false;
        }
        provider->update();
    }
    if (provider->status() == Status::Done)
        provider->finish();

    if (provider->status() != Status::Finished)
    {
        message = context + ": provider \"" + providerId +
                  "\" failed while producing its outputs";
        for (const auto &entry : provider->errors())
            message += "\n  - " + entry.message;
        return false;
    }
    return true;
}

bool ModelInitializer::applyComponents(std::string &message)
{
    // Providers before consumers: a binding's value is the provider's
    // output after it has run, so the provider must be applied — and run —
    // before the consumer's arguments are. A binding-free composition is
    // one stage in document order, i.e. exactly the old behaviour.
    std::vector<std::vector<std::string>> stages;
    if (!bindingStages(m_spec, stages, message))
        return false;
    const int stageCount = static_cast<int>(stages.size());

    for (int stageIndex = 0; stageIndex < stageCount; ++stageIndex)
    for (const std::string &stagedId : stages[stageIndex])
    {
        const ComponentSpec &block = *m_spec.component(stagedId);
        const std::string id = block.id;
        HydroCouple::IModelComponent *component = m_resolver(id);
        if (m_progress)
            m_progress(stageIndex, stageCount, id, "initializing");

        // ── execution mode "open": values come from a recorded run ───────
        if (block.mode == ExecutionMode::Open)
        {
            // A component that knows how to load its own results is taken
            // at its word; otherwise (and whenever no live instance
            // exists) the SDK substitutes a ResultsModelComponent.
            if (component)
            {
                component->initialize();
                if (component->status() ==
                    HydroCouple::IModelComponent::ComponentStatus::Finished)
                    continue;
            }
            std::string openMessage;
            if (!openRecordedComponent(block, openMessage))
            {
                message = openMessage;
                return false;
            }
            HydroCouple::IModelComponent *opened = m_opened.back().get();
            opened->initialize();
            if (opened->status() !=
                HydroCouple::IModelComponent::ComponentStatus::Finished)
            {
                message = "Component \"" + id +
                          "\" (execution mode \"open\") failed to load its "
                          "recorded results";
                for (const auto &entry : opened->errors())
                    message += "\n  - " + entry.message;
                return false;
            }
            continue;
        }

        {
            for (const auto &[argId, payload] : block.arguments.items())
            {
                HydroCouple::IArgument *argument =
                    findById(component->arguments(), argId);
                std::string argMessage;
                if (isArgumentBinding(payload))
                {
                    const auto &from = payload[kArgumentBindingKey];
                    const std::string providerId =
                        from["component"].get<std::string>();
                    const std::string outputId =
                        from["output"].get<std::string>();
                    const std::string context = "Component \"" + id +
                                                "\", argument \"" + argId +
                                                "\"";
                    if (m_progress)
                        m_progress(stageIndex, stageCount, providerId,
                                   "running provider");
                    if (!ensureProviderFinished(providerId, context, message))
                        return false;
                    HydroCouple::IOutput *output = findById(
                        this->component(providerId)->outputs(), outputId);
                    if (!output)
                    {
                        message = context + ": provider \"" + providerId +
                                  "\" has no output \"" + outputId + "\"";
                        return false;
                    }
                    if (!argument->initialize(
                            static_cast<const HydroCouple::IComponentDataItem &>(
                                *output),
                            argMessage))
                    {
                        message = context + " rejected the bound output \"" +
                                  outputId + "\": " + argMessage;
                        return false;
                    }
                }
                else if (isSidecarRef(payload))
                {
                    SidecarRef ref;
                    if (!parseSidecarRef(payload, ref, argMessage))
                    {
                        message = "Component \"" + id + "\", argument \"" +
                                  argId + "\": " + argMessage;
                        return false;
                    }
                    if (ref.path.is_relative())
                    {
                        const std::filesystem::path base =
                            !m_sidecarDirectory.empty() ? m_sidecarDirectory
                            : !m_documentDirectory.empty()
                                ? m_documentDirectory
                                : std::filesystem::path(".");
                        ref.path = base / ref.path;
                    }
                    std::vector<std::byte> bytes;
                    if (!readSidecarBytes(ref, bytes, argMessage))
                    {
                        message = "Component \"" + id + "\", argument \"" +
                                  argId + "\": " + argMessage;
                        return false;
                    }
                    SidecarSourceItem source(std::move(ref),
                                             std::move(bytes));
                    if (!argument->initialize(source, argMessage))
                    {
                        message = "Component \"" + id + "\", argument \"" +
                                  argId + "\": " + argMessage;
                        return false;
                    }
                }
                else if (!argument->initialize(
                             resolvedArgument(payload, m_documentDirectory).dump(), AT::JSON,
                                               argMessage))
                {
                    message = "Component \"" + id + "\", argument \"" +
                              argId + "\": " + argMessage;
                    return false;
                }
            }
        }

        component->initialize();

        // A component opened from recorded results legitimately finishes
        // during initialize() — its values are already computed. Every
        // other mode must reach Initialized.
        using Status = HydroCouple::IModelComponent::ComponentStatus;
        const Status status = component->status();
        const bool acceptable =
            status == Status::Initialized ||
            (block.mode == ExecutionMode::Open && status == Status::Finished);
        if (!acceptable)
        {
            message = "Component \"" + id + "\" failed to reach " +
                      (block.mode == ExecutionMode::Open
                           ? "Initialized or Finished"
                           : "Initialized") +
                      " after initialize()";
            for (const auto &entry : component->errors())
                message += "\n  - " + entry.message;
            return false;
        }
    }
    message.clear();
    return true;
}

HydroCouple::IOutput *ModelInitializer::buildAdaptedChain(
    const ConnectionSpec &link, HydroCouple::IOutput *provider,
    HydroCouple::IInput *consumer, const std::string &context,
    std::string &message)
{
    HydroCouple::IOutput *current = provider;

    for (const AdaptedOutputSpec &step : link.adaptedOutputs)
    {
        HydroCouple::IModelComponent *owner = current->modelComponent();
        HydroCouple::IModelComponentInfo *info =
            owner ? owner->componentInfo() : nullptr;

        // Component-info factories first — a component may deliberately
        // shadow a standalone factory id — then the host's standalone
        // factories from the resolver seam.
        std::vector<HydroCouple::IAdaptedOutputFactory *> candidates;
        size_t infoCount = 0;
        if (info)
        {
            for (HydroCouple::IAdaptedOutputFactory *factory :
                 info->adaptedOutputFactories())
                candidates.push_back(factory);
            infoCount = candidates.size();
        }
        if (m_adapterFactoryResolver)
        {
            for (HydroCouple::IAdaptedOutputFactory *factory :
                 m_adapterFactoryResolver())
                candidates.push_back(factory);
        }

        if (candidates.empty())
        {
            message = context + ": adapted output \"" + step.id +
                      "\" requested but the provider's component exposes no "
                      "adapter factories and no standalone adapter "
                      "factories are installed";
            return nullptr;
        }

        HydroCouple::IAdaptedOutput *created = nullptr;
        for (HydroCouple::IAdaptedOutputFactory *factory : candidates)
        {
            if (!factory)
                continue;
            if (!step.factory.empty() && factory->id() != step.factory)
                continue;

            for (HydroCouple::IIdentity *available :
                 factory->getAvailableAdaptedOutputIds(current, consumer))
            {
                if (!available || available->id() != step.id)
                    continue;
                std::unique_ptr<HydroCouple::IAdaptedOutput> adapted =
                    factory->createAdaptedOutput(available, current, consumer);
                if (!adapted)
                {
                    message = context + ": factory \"" + factory->id() +
                              "\" returned no adapted output for \"" +
                              step.id + "\"";
                    return nullptr;
                }
                created = adapted.get();
                m_adaptedOutputs.push_back(std::move(adapted));
                break;
            }
            if (created)
                break;
        }

        if (!created)
        {
            message = context + ": no adapted output \"" + step.id +
                      "\" is offered for output \"" + current->id() +
                      "\" (searched " + std::to_string(infoCount) +
                      " factories on component \"" +
                      (owner ? owner->id() : std::string("?")) + "\" and " +
                      std::to_string(candidates.size() - infoCount) +
                      " standalone factories" +
                      (step.factory.empty()
                           ? std::string()
                           : (", factory \"" + step.factory + "\" requested")) +
                      ")";
            return nullptr;
        }

        // Adapted-output arguments are applied before initialize(), the
        // same contract component arguments follow.
        for (const auto &[argId, payload] : step.arguments.items())
        {
            HydroCouple::IArgument *argument =
                findById(created->arguments(), argId);
            if (!argument)
            {
                message = context + ": adapted output \"" + step.id +
                          "\" has no argument \"" + argId + "\"";
                return nullptr;
            }
            std::string argMessage;
            if (!argument->initialize(
                    resolvedArgument(payload, m_documentDirectory).dump(),
                    AT::JSON, argMessage))
            {
                message = context + ": adapted output \"" + step.id +
                          "\", argument \"" + argId + "\": " + argMessage;
                return nullptr;
            }
        }

        created->initialize();
        current = created;
    }

    return current;
}

bool ModelInitializer::applyConnections(std::string &message)
{
    int index = 0;
    for (const ConnectionSpec &link : m_spec.connections)
    {
        const std::string context = "connections[" + std::to_string(index) + "]";

        HydroCouple::IModelComponent *source = component(link.fromComponent);
        HydroCouple::IModelComponent *target = component(link.toComponent);
        if (!source || !target)
        {
            message = context + ": unknown component id";
            return false;
        }

        HydroCouple::IOutput *output = findById(source->outputs(), link.output);
        if (!output)
        {
            message = context + ": component \"" + source->id() +
                      "\" has no output \"" + link.output + "\"";
            return false;
        }
        HydroCouple::IInput *input = findById(target->inputs(), link.input);
        if (!input)
        {
            message = context + ": component \"" + target->id() +
                      "\" has no input \"" + link.input + "\"";
            return false;
        }

        HydroCouple::IOutput *effective =
            buildAdaptedChain(link, output, input, context, message);
        if (!effective)
            return false;

        // A multi-input's role is resolved here and travels with the call.
        HydroCouple::IIdentity *role = nullptr;
        if (auto *multi = dynamic_cast<HydroCouple::IMultiInput *>(input);
            multi && !link.role.empty())
        {
            for (HydroCouple::IIdentity *label : multi->providerLabels())
            {
                if (label && label->id() == link.role)
                {
                    role = label;
                    break;
                }
            }
            if (!role)
            {
                message = context + ": input \"" + link.input +
                          "\" has no provider role \"" + link.role + "\"";
                return false;
            }
        }

        // IOutput::addConsumer() is the single wiring entry point for every
        // input: it checks canConsume(), records the consumer and calls
        // setProvider() -- or addProvider() with the role for a multi-input,
        // so the output's consumers() lists the multi-input too.
        try
        {
            effective->addConsumer(input, role);
        }
        catch (const std::exception &e)
        {
            message = context + ": " + e.what();
            return false;
        }
        ++index;
    }
    message.clear();
    return true;
}

// ── Persistence (round trip) ──────────────────────────────────────────────

nlohmann::json ModelInitializer::serialize(
    const std::vector<std::string> &componentIds, std::string &message) const
{
    // The write side of Composition Specification v1: preserve the blocks
    // the initializer does not own (metadata, workflow, writers, run,
    // per-component execution modes) and regenerate what it does.
    CompositionSpec out;
    out.schemaVersion = kCompositionSchemaVersion;
    out.metadata      = m_spec.metadata;
    out.workflow      = m_spec.workflow;
    out.writers       = m_spec.writers;
    out.runManifest   = m_spec.runManifest;

    nlohmann::json document;
    document["components"]  = nlohmann::json::array();
    document["connections"] = nlohmann::json::array();

    for (const std::string &id : componentIds)
    {
        HydroCouple::IModelComponent *component = m_resolver(id);
        if (!component)
        {
            message = "serialize: unknown component id \"" + id + "\"";
            return {};
        }

        nlohmann::json block;
        block["id"]        = id;
        const ComponentSpec *previous = m_spec.component(id);
        if (previous)
        {
            if (!previous->caption.empty())
                block["caption"] = previous->caption;
            if (!previous->info.empty())
            {
                nlohmann::json info = nlohmann::json::object();
                if (!previous->info.library.empty())
                    info["library"] = previous->info.library;
                if (!previous->info.componentInfoId.empty())
                    info["component_info_id"] = previous->info.componentInfoId;
                block["info"] = std::move(info);
            }
            if (previous->mode != ExecutionMode::Run ||
                !previous->resultsManifest.empty())
            {
                nlohmann::json execution;
                execution["mode"] = executionModeName(previous->mode);
                if (!previous->resultsManifest.empty())
                    execution["results"] = previous->resultsManifest;
                block["execution"] = std::move(execution);
            }
        }
        block["arguments"] = nlohmann::json::object();
        for (HydroCouple::IArgument *argument : component->arguments())
        {
            // A bound argument round-trips as the reference it is: the
            // produced value belongs to the provider's next run, and a
            // document that baked it in would go quietly stale.
            if (previous && previous->arguments.contains(argument->id()) &&
                isArgumentBinding(previous->arguments[argument->id()]))
            {
                block["arguments"][argument->id()] =
                    previous->arguments[argument->id()];
                continue;
            }
            std::string argMessage;
            const int64_t elementSize =
                HydroCouple::Helpers::dataKindSize(argument->dataKind());
            int64_t valueBytes = elementSize;
            for (int64_t extent : argument->shape())
                valueBytes *= extent;
            if (!m_sidecarDirectory.empty() && elementSize > 0 &&
                valueBytes > m_sidecarThresholdBytes)
            {
                nlohmann::json ref;
                const std::filesystem::path sidecarPath =
                    m_sidecarDirectory / (id + "_" + argument->id() + ".bin");
                if (!writeSidecar(*argument, sidecarPath, ref, argMessage))
                {
                    message = "serialize: component \"" + id +
                              "\", argument \"" + argument->id() +
                              "\": " + argMessage;
                    return {};
                }
                block["arguments"][argument->id()] = std::move(ref);
                continue;
            }
            std::string value;
            if (!argument->serialize(AT::JSON, value, argMessage))
            {
                message = "serialize: component \"" + id +
                          "\", argument \"" + argument->id() +
                          "\": " + argMessage;
                return {};
            }
            block["arguments"][argument->id()] = nlohmann::json::parse(value);
        }
        document["components"].push_back(std::move(block));

        // Connections reproduced from live wiring of this component's
        // inputs. A provider may be a chain TAIL (an IAdaptedOutput whose
        // modelComponent() is null): the authored endpoint is the chain's
        // root output, and the steps in between must be re-emitted or the
        // whole adapted connection silently vanishes from the document.
        for (HydroCouple::IInput *input : component->inputs())
        {
            std::vector<HydroCouple::IOutput *> providers;
            if (auto *multi = dynamic_cast<HydroCouple::IMultiInput *>(input))
                providers = multi->providers();
            else if (input->provider())
                providers.push_back(input->provider());

            // Live objects cannot answer everything: offering ids (instance
            // ids carry disambiguating ordinals) and multi-input roles (the
            // role→provider map never leaves the input) come from the
            // authored spec, matched by endpoints and claimed once each so
            // two same-endpoint links keep distinct roles.
            std::vector<const ConnectionSpec *> claimed;

            for (HydroCouple::IOutput *provider : providers)
            {
                if (!provider)
                    continue;

                std::vector<HydroCouple::IAdaptedOutput *> chain;
                HydroCouple::IOutput *root = provider;
                while (auto *adapted =
                           dynamic_cast<HydroCouple::IAdaptedOutput *>(root))
                {
                    chain.push_back(adapted);
                    root = adapted->adaptee();
                }
                std::reverse(chain.begin(), chain.end());

                if (!root || !root->modelComponent())
                    continue;

                const ConnectionSpec *authored = nullptr;
                for (const ConnectionSpec &link : m_spec.connections)
                {
                    if (link.fromComponent != root->modelComponent()->id() ||
                        link.output != root->id() || link.toComponent != id ||
                        link.input != input->id())
                        continue;
                    if (std::find(claimed.begin(), claimed.end(), &link) !=
                        claimed.end())
                        continue;
                    authored = &link;
                    claimed.push_back(&link);
                    break;
                }

                nlohmann::json from{{"component", root->modelComponent()->id()},
                                    {"output", root->id()}};

                if (!chain.empty())
                {
                    nlohmann::json steps = nlohmann::json::array();
                    for (size_t j = 0; j < chain.size(); ++j)
                    {
                        const AdaptedOutputSpec *authoredStep =
                            (authored &&
                             authored->adaptedOutputs.size() == chain.size())
                                ? &authored->adaptedOutputs[j]
                                : nullptr;

                        nlohmann::json step;
                        step["id"] =
                            authoredStep ? authoredStep->id : chain[j]->id();

                        HydroCouple::IAdaptedOutputFactory *factory =
                            chain[j]->adaptedOutputFactory();
                        if (factory)
                            step["factory"] = factory->id();
                        else if (authoredStep && !authoredStep->factory.empty())
                            step["factory"] = authoredStep->factory;

                        // Arguments come from the LIVE adapter, so a value
                        // mutated after the chain was built round-trips.
                        nlohmann::json arguments = nlohmann::json::object();
                        for (HydroCouple::IArgument *argument :
                             chain[j]->arguments())
                        {
                            if (!argument)
                                continue;
                            std::string value;
                            std::string argMessage;
                            if (argument->serialize(AT::JSON, value,
                                                    argMessage))
                                arguments[argument->id()] =
                                    nlohmann::json::parse(value);
                        }
                        if (!arguments.empty())
                            step["arguments"] = std::move(arguments);

                        steps.push_back(std::move(step));
                    }
                    from["adapted_outputs"] = std::move(steps);
                }

                nlohmann::json to{{"component", id}, {"input", input->id()}};
                if (authored && !authored->role.empty())
                    to["role"] = authored->role;

                document["connections"].push_back(
                    {{"from", std::move(from)}, {"to", std::move(to)}});
            }
        }
    }

    // Blocks the initializer carries but does not regenerate.
    nlohmann::json carried = out.toJson();
    document["schema_version"] = carried["schema_version"];
    for (const char *key : {"metadata", "workflow", "writers", "run"})
    {
        if (carried.contains(key))
            document[key] = carried[key];
    }

    message.clear();
    return document;
}

bool ModelInitializer::serializeToFile(
    const std::vector<std::string> &componentIds,
    const std::filesystem::path &path, std::string &message) const
{
    const nlohmann::json document = serialize(componentIds, message);
    if (document.is_null() || (document.empty() && !message.empty()))
        return false;

    std::error_code ec;
    if (path.has_parent_path())
        std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream file(path);
    if (!file)
    {
        message = "Cannot open '" + path.string() + "' for writing";
        return false;
    }
    file << document.dump(2) << '\n';
    return static_cast<bool>(file);
}

} // namespace HydroCouple::SDK::IO
