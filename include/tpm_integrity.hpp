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
#pragma once

#include <sdbusplus/asio/connection.hpp>
#include <sdbusplus/bus/match.hpp>
#include <sdbusplus/server/object.hpp>
#include <xyz/openbmc_project/Association/Definitions/server.hpp>
#include <xyz/openbmc_project/Attestation/ComponentIntegrity/server.hpp>
#include <xyz/openbmc_project/Attestation/IdentityAuthentication/server.hpp>
#include <xyz/openbmc_project/Attestation/TPMMeasurementSet/server.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <variant>
#include <vector>

namespace phosphor
{
namespace smbios
{

using ComponentIntegrityIntf =
    sdbusplus::server::xyz::openbmc_project::attestation::ComponentIntegrity;
using IdentityAuthenticationIntf = sdbusplus::server::xyz::openbmc_project::
    attestation::IdentityAuthentication;
using TPMMeasurementSetIntf =
    sdbusplus::server::xyz::openbmc_project::attestation::TPMMeasurementSet;
using AssociationIntf =
    sdbusplus::server::xyz::openbmc_project::association::Definitions;

/** @brief One PCR measurement entry, as carried on D-Bus. */
using MeasurementEntry =
    std::map<std::string, std::variant<uint32_t, std::string,
                                       std::vector<uint8_t>, uint64_t>>;
using MeasurementList = std::vector<MeasurementEntry>;

/** D-Bus namespace for component integrity objects. */
static constexpr const char* componentIntegrityRoot =
    "/xyz/openbmc_project/component_integrity";
/** D-Bus namespace under which the certificate manager publishes TPM
 *  endorsement certificates, one manager instance per TPM, named by the
 *  TPM's inventory leaf. */
static constexpr const char* tpmCertRoot = "/xyz/openbmc_project/certs/tpm";
/** Directory holding the persisted measurement sets. */
static constexpr const char* tpmMeasurementDir = "/var/lib/smbios";

/** Upper bound on entries accepted in one set. PCR 0-7 over the SHA256 and
 *  SHA384 banks is sixteen. */
static constexpr size_t maxMeasurementEntries = 64;
/** Highest PCR index a TPM 2.0 PC client platform defines. */
static constexpr uint32_t maxPcrIndex = 23;

/**
 * @brief Check a measurement set.
 *
 * Every entry must carry Pcr (uint32, 0-23), HashAlgorithm (a TCG algorithm
 * registry name) and Digest (raw bytes whose length matches the algorithm).
 * A Pcr and HashAlgorithm pair may appear once, and the set may hold at most
 * 64 entries. Other keys, including Updated, are ignored.
 *
 * @param[in] measurements - the set to check
 * @return std::nullopt if valid, otherwise the reason for the first failure
 */
std::optional<std::string> validateMeasurements(
    const MeasurementList& measurements);

class TpmIntegrity :
    public sdbusplus::server::object_t<ComponentIntegrityIntf,
                                       IdentityAuthenticationIntf,
                                       TPMMeasurementSetIntf, AssociationIntf>
{
  public:
    TpmIntegrity() = delete;
    ~TpmIntegrity() override = default;
    TpmIntegrity(const TpmIntegrity&) = delete;
    TpmIntegrity& operator=(const TpmIntegrity&) = delete;
    TpmIntegrity(TpmIntegrity&&) = delete;
    TpmIntegrity& operator=(TpmIntegrity&&) = delete;

    /**
     * @param[in] bus - D-Bus connection
     * @param[in] tpmId - leaf name of the TPM inventory object, e.g. TPM_0
     * @param[in] tpmInventoryPath - full path of the TPM inventory object
     * @param[in] systemPath - inventory object the TPM protects
     * @param[in] storeDir - directory for the persisted measurement set
     */
    TpmIntegrity(sdbusplus::asio::connection& bus, const std::string& tpmId,
                 const std::string& tpmInventoryPath,
                 const std::string& systemPath,
                 const std::filesystem::path& storeDir = tpmMeasurementDir);

    /** @brief Refresh after an SMBIOS rebuild. Updates in place; the
     *  measurement set and certificate link are kept. */
    void update(const std::string& systemPath, const std::string& specVersion);

    /** @brief Validate and replace the measurement set. Implements
     *  xyz.openbmc_project.Attestation.TPMMeasurementSet.UpdateMeasurements.
     *  @throws InvalidArgument if any entry is invalid; the set is unchanged.
     *  @throws InternalFailure if the set cannot be persisted; the set is
     *  unchanged. */
    void updateMeasurements(MeasurementList measurements) override;

    /** @return leaf name, e.g. TPM_0 */
    const std::string& id() const
    {
        return tpmId;
    }

  private:
    std::filesystem::path storeFile() const;

    sdbusplus::asio::connection& bus;
    /** Expires with this object, so a late D-Bus reply is ignored. */
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    std::string tpmId;
    std::string inventoryPath;
    std::string protectedSystemPath;
    std::filesystem::path storeDirectory;
    std::set<std::string> certPaths;

    std::unique_ptr<sdbusplus::bus::match_t> certMatch;

    /** @brief Certificates for this TPM live below this path. */
    std::string certManagerPath() const;

    void refreshAssociations();
    void watchCertificates();
    /** @brief The certificate manager's objects, as GetManagedObjects
     *  returns them. */
    using CertObjects =
        std::map<sdbusplus::message::object_path,
                 std::map<std::string,
                          std::map<std::string,
                                   std::variant<std::string, uint64_t,
                                                std::vector<std::string>>>>>;

    /** @param[in] service - bus name of the certificate manager */
    void refreshCertificates(const std::string& service);
    /** @brief Link the certificates among the manager's objects. */
    void applyCertificates(const CertObjects& objects);

    /** @brief Restore the persisted set, if present and still valid. */
    void loadMeasurements();
    /** @brief Write the set. @return false on failure. */
    bool saveMeasurements(const MeasurementList& measurements,
                          uint64_t updatedMs) const;
};

} // namespace smbios
} // namespace phosphor
