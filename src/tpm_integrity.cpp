/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "tpm_integrity.hpp"

#include <nlohmann/json.hpp>
#include <phosphor-logging/lg2.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <fstream>
#include <map>
#include <set>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>

namespace phosphor
{
namespace smbios
{

namespace
{

using InvalidArgument =
    sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument;
using InternalFailure =
    sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure;

constexpr const char* keyPcr = "Pcr";
constexpr const char* keyHashAlgorithm = "HashAlgorithm";
constexpr const char* keyDigest = "Digest";
constexpr const char* keyUpdated = "Updated";

constexpr const char* certInterface = "xyz.openbmc_project.Certs.Certificate";
/** phosphor-certificate-manager's bus name for a TPM instance, followed by
 *  the TPM id. */
constexpr std::string_view certManagerService =
    "xyz.openbmc_project.Certs.Manager.Tpm.";

constexpr const char* assocCertForward = "responder_identitified_by";
constexpr const char* assocCertReverse = "identifying_responder";
constexpr const char* assocReportingForward = "reporting";
constexpr const char* assocReportingReverse = "reported_by";
constexpr const char* assocAuthForward = "authenticating";
constexpr const char* assocAuthReverse = "authenticated_by";

/** TCG Algorithm Registry names accepted in HashAlgorithm, with the digest
 *  length each implies. */
constexpr std::array<std::pair<std::string_view, size_t>, 8> digestLengths{{
    {"SHA1", 20},
    {"SHA256", 32},
    {"SHA384", 48},
    {"SHA512", 64},
    {"SM3_256", 32},
    {"SHA3_256", 32},
    {"SHA3_384", 48},
    {"SHA3_512", 64},
}};

template <typename T>
const T* getField(const MeasurementEntry& entry, const char* key)
{
    auto it = entry.find(key);
    if (it == entry.end())
    {
        return nullptr;
    }
    return std::get_if<T>(&it->second);
}

std::optional<size_t> digestLength(std::string_view algorithm)
{
    for (const auto& [name, length] : digestLengths)
    {
        if (name == algorithm)
        {
            return length;
        }
    }
    return std::nullopt;
}

/** @return why the entry is invalid, or std::nullopt if it is valid */
std::optional<std::string> validateEntry(
    const MeasurementEntry& entry,
    std::set<std::pair<uint32_t, std::string>>& seen)
{
    const auto* pcr = getField<uint32_t>(entry, keyPcr);
    const auto* algorithm = getField<std::string>(entry, keyHashAlgorithm);
    const auto* digest = getField<std::vector<uint8_t>>(entry, keyDigest);

    if (pcr == nullptr || algorithm == nullptr || digest == nullptr)
    {
        return "Pcr, HashAlgorithm and Digest are required";
    }
    if (*pcr > maxPcrIndex)
    {
        return "Pcr " + std::to_string(*pcr) + " is above " +
               std::to_string(maxPcrIndex);
    }
    std::optional<size_t> length = digestLength(*algorithm);
    if (!length)
    {
        return "unknown HashAlgorithm " + *algorithm;
    }
    if (digest->size() != *length)
    {
        return *algorithm + " digest is " + std::to_string(digest->size()) +
               " bytes, expected " + std::to_string(*length);
    }
    if (!seen.emplace(*pcr, *algorithm).second)
    {
        return "Pcr " + std::to_string(*pcr) + " " + *algorithm +
               " appears twice";
    }
    return std::nullopt;
}

} // namespace

std::optional<std::string> validateMeasurements(
    const MeasurementList& measurements)
{
    if (measurements.size() > maxMeasurementEntries)
    {
        return std::to_string(measurements.size()) + " entries, at most " +
               std::to_string(maxMeasurementEntries) + " allowed";
    }

    std::set<std::pair<uint32_t, std::string>> seen;
    for (size_t i = 0; i < measurements.size(); ++i)
    {
        if (auto error = validateEntry(measurements[i], seen))
        {
            return "entry " + std::to_string(i) + ": " + *error;
        }
    }
    return std::nullopt;
}

TpmIntegrity::TpmIntegrity(
    sdbusplus::asio::connection& bus, const std::string& tpmId,
    const std::string& tpmInventoryPath, const std::string& systemPath,
    const std::filesystem::path& storeDir) :
    sdbusplus::server::object_t<ComponentIntegrityIntf,
                                IdentityAuthenticationIntf,
                                TPMMeasurementSetIntf, AssociationIntf>(
        bus, (std::string(componentIntegrityRoot) + "/" + tpmId).c_str()),
    bus(bus), tpmId(tpmId), inventoryPath(tpmInventoryPath),
    protectedSystemPath(systemPath), storeDirectory(storeDir)
{
    type(SecurityTechnologyType::TPM);

    loadMeasurements();
    refreshAssociations();

    watchCertificates();
    refreshCertificates(std::string(certManagerService) + tpmId);
}

void TpmIntegrity::update(const std::string& systemPath,
                          const std::string& specVersion)
{
    typeVersion(specVersion);
    if (protectedSystemPath != systemPath)
    {
        protectedSystemPath = systemPath;
        refreshAssociations();
    }
}

std::filesystem::path TpmIntegrity::storeFile() const
{
    return storeDirectory / ("tpm_measurements_" + tpmId + ".json");
}

std::string TpmIntegrity::certManagerPath() const
{
    return std::string(tpmCertRoot) + "/" + tpmId;
}

void TpmIntegrity::updateMeasurements(MeasurementList newMeasurements)
{
    if (auto reason = validateMeasurements(newMeasurements))
    {
        lg2::error("Rejected TPM measurement set for {TPM}: {REASON}", "TPM",
                   tpmId, "REASON", *reason);
        throw InvalidArgument();
    }

    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    for (auto& entry : newMeasurements)
    {
        entry[keyUpdated] = now;
    }

    if (!saveMeasurements(newMeasurements, now))
    {
        throw InternalFailure();
    }

    measurements(std::move(newMeasurements));
    lastUpdated(now);
}

bool TpmIntegrity::saveMeasurements(const MeasurementList& set,
                                    uint64_t updatedMs) const
{
    nlohmann::json entries = nlohmann::json::array();
    for (const auto& entry : set)
    {
        entries.push_back({
            {keyPcr, *getField<uint32_t>(entry, keyPcr)},
            {keyHashAlgorithm, *getField<std::string>(entry, keyHashAlgorithm)},
            {keyDigest, *getField<std::vector<uint8_t>>(entry, keyDigest)},
        });
    }
    nlohmann::json doc = {
        {"LastUpdated", updatedMs},
        {"Measurements", std::move(entries)},
    };

    std::error_code ec;
    std::filesystem::create_directories(storeDirectory, ec);

    std::ofstream file(storeFile(), std::ios_base::trunc);
    if (!file.good())
    {
        lg2::error("Open TPM measurement file failure: {FILE}", "FILE",
                   storeFile().string());
        return false;
    }

    file.exceptions(std::ofstream::badbit | std::ofstream::failbit);
    try
    {
        file << doc.dump();
        file.close();
    }
    catch (const std::ofstream::failure& e)
    {
        lg2::error("Write TPM measurement file error: {E}", "E", e.what());
        return false;
    }
    return true;
}

void TpmIntegrity::loadMeasurements()
{
    const std::filesystem::path file = storeFile();
    std::error_code ec;
    if (!std::filesystem::exists(file, ec))
    {
        return;
    }

    MeasurementList restored;
    uint64_t updated = 0;
    try
    {
        std::ifstream in(file);
        nlohmann::json doc = nlohmann::json::parse(in);
        updated = doc.at("LastUpdated").get<uint64_t>();
        for (const auto& item : doc.at("Measurements"))
        {
            restored.push_back({
                {keyPcr, item.at(keyPcr).get<uint32_t>()},
                {keyHashAlgorithm,
                 item.at(keyHashAlgorithm).get<std::string>()},
                {keyDigest, item.at(keyDigest).get<std::vector<uint8_t>>()},
                {keyUpdated, updated},
            });
        }
    }
    catch (const std::exception& e)
    {
        lg2::error("Ignoring {FILE}: {ERR}", "FILE", file.string(), "ERR",
                   e.what());
        return;
    }

    if (auto reason = validateMeasurements(restored))
    {
        lg2::error("Ignoring {FILE}: {REASON}", "FILE", file.string(), "REASON",
                   *reason);
        return;
    }

    measurements(std::move(restored));
    lastUpdated(updated);
}

void TpmIntegrity::refreshAssociations()
{
    std::vector<std::tuple<std::string, std::string, std::string>> assocs;
    if (!inventoryPath.empty())
    {
        assocs.emplace_back(assocReportingForward, assocReportingReverse,
                            inventoryPath);
    }
    if (!protectedSystemPath.empty())
    {
        assocs.emplace_back(assocAuthForward, assocAuthReverse,
                            protectedSystemPath);
    }
    for (const auto& cert : certPaths)
    {
        assocs.emplace_back(assocCertForward, assocCertReverse, cert);
    }
    associations(std::move(assocs));
}

void TpmIntegrity::watchCertificates()
{
    namespace rules = sdbusplus::bus::match::rules;
    certMatch = std::make_unique<sdbusplus::bus::match_t>(
        bus,
        rules::type::signal() +
            rules::interface("org.freedesktop.DBus.ObjectManager") +
            rules::argNpath(0, certManagerPath() + "/"),
        // Ask the sender: cert-manager signals its restored certificates
        // before it owns its well-known name.
        [this](sdbusplus::message_t& msg) {
            refreshCertificates(msg.get_sender());
        });
}

void TpmIntegrity::refreshCertificates(const std::string& service)
{
    std::weak_ptr<bool> weak = alive;
    bus.async_method_call(
        [this, weak](const boost::system::error_code& ec,
                     const CertObjects& objects) {
            if (weak.expired())
            {
                return;
            }
            if (ec)
            {
                lg2::debug("Cannot read certificates for {TPM}: {ERR}", "TPM",
                           tpmId, "ERR", ec.message());
                return;
            }
            applyCertificates(objects);
        },
        service, certManagerPath(), "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects");
}

void TpmIntegrity::applyCertificates(const CertObjects& objects)
{
    std::set<std::string> found;
    for (const auto& [path, interfaces] : objects)
    {
        if (interfaces.contains(certInterface))
        {
            found.insert(path.str);
        }
    }
    if (found != certPaths)
    {
        certPaths = std::move(found);
        refreshAssociations();
    }
}

} // namespace smbios
} // namespace phosphor
