/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2024 NVIDIA CORPORATION &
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
#include "tpm.hpp"

#include <phosphor-logging/lg2.hpp>

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <sstream>

namespace phosphor
{
namespace smbios
{

void Tpm::tpmInfoUpdate(uint8_t* smbiosTableStorage,
                        const std::string& motherboard)
{
    storage = smbiosTableStorage;
    motherboardPath = motherboard;

    // The board that physically holds the TPM.
    std::vector<std::tuple<std::string, std::string, std::string>> assocs;
    if (!motherboardPath.empty())
    {
        assocs.emplace_back("contained_by", "containing", motherboardPath);
    }
    associations(std::move(assocs));

    if (!integrity)
    {
        try
        {
            integrity = std::make_unique<TpmIntegrity>(
                bus, std::filesystem::path(objectPath).filename().string(),
                objectPath, motherboardPath);
        }
        catch (const std::exception& e)
        {
            lg2::error("Failed to publish component integrity for {TPM}: {ERR}",
                       "TPM", objectPath, "ERR", e.what());
        }
    }

    trustedComponentType(trustedComponent::ComponentAttachType::Discrete);

    // No table from the host yet: assume enabled until it reports otherwise.
    if (storage == nullptr)
    {
        setEnabled(true);
        if (prettyName().empty())
        {
            prettyName(std::filesystem::path(objectPath).filename().string());
        }
        return;
    }

    // Require only the fixed fields we read; trailing OEM bytes are optional.
    uint8_t* dataIn = getSMBIOSTypeIndexPtr(
        storage, tpmDeviceType, tpmId, offsetof(TPMInfo, oem),
        storage + smbiosTableStorageSize);
    // A table without this TPM's type 43 record: the host disabled the TPM.
    if (dataIn == nullptr)
    {
        setEnabled(false);
        return;
    }
    auto tpmInfo = reinterpret_cast<struct TPMInfo*>(dataIn);

    present(true);
    setEnabled(true);
    purpose(softwareversion::VersionPurpose::Other);
    tpmVendor(tpmInfo);
    tpmFirmwareVersion(tpmInfo);
    tpmDescription(tpmInfo->description, tpmInfo->length, dataIn);
    if (integrity)
    {
        integrity->update(motherboardPath,
                          std::to_string(tpmInfo->specMajor) + "." +
                              std::to_string(tpmInfo->specMinor));
    }
}

void Tpm::tpmVendor(const struct TPMInfo* tpmInfo)
{
    constexpr int vendorIdLength = 4;
    // Specified as four ASCII characters, as defined by TCG Vendor ID
    char vendorId[vendorIdLength + 1];
    int i;
    for (i = 0; i < vendorIdLength && tpmInfo->vendor[i] != '\0'; i++)
    {
        if (std::isprint(tpmInfo->vendor[i]))
        {
            vendorId[i] = tpmInfo->vendor[i];
        }
        else
        {
            vendorId[i] = '.';
        }
    }
    vendorId[i] = '\0';
    manufacturer(vendorId);
}

void Tpm::tpmFirmwareVersion(const struct TPMInfo* tpmInfo)
{
    std::stringstream stream;

    if (tpmInfo->specMajor == tpmMajorVersion1)
    {
        auto ver = reinterpret_cast<const struct TPMVersionSpec1*>(
            &tpmInfo->firmwareVersion1);
        stream << ver->revMajor << "." << ver->revMinor;
    }
    else if (tpmInfo->specMajor == tpmMajorVersion2)
    {
        auto ver = reinterpret_cast<const struct TPMVersionSpec2*>(
            &tpmInfo->firmwareVersion1);
        stream << ver->revMajor << "." << ver->revMinor;
    }
    version(stream.str());
}

void Tpm::tpmDescription(const uint8_t positionNum, const uint8_t structLen,
                         uint8_t* dataIn)
{
    std::string result = positionToString(positionNum, structLen, dataIn,
                                          storage + smbiosTableStorageSize);
    prettyName(result);
}
} // namespace smbios
} // namespace phosphor
