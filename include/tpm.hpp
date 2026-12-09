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
#pragma once
#include "smbios_mdrv2.hpp"
#include "tpm_integrity.hpp"

#include <sdbusplus/asio/connection.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/Asset/server.hpp>
#include <xyz/openbmc_project/Inventory/Item/TrustedComponent/server.hpp>
#include <xyz/openbmc_project/Inventory/Item/server.hpp>
#include <xyz/openbmc_project/Object/Enable/server.hpp>
#include <xyz/openbmc_project/Software/Version/server.hpp>

#include <string>
#include <tuple>
#include <vector>

namespace phosphor
{

namespace smbios
{

using trustedComponent =
    sdbusplus::server::xyz::openbmc_project::inventory::item::TrustedComponent;
using asset =
    sdbusplus::server::xyz::openbmc_project::inventory::decorator::Asset;
using Item = sdbusplus::server::xyz::openbmc_project::inventory::Item;
using softwareversion =
    sdbusplus::server::xyz::openbmc_project::software::Version;
using enable = sdbusplus::server::xyz::openbmc_project::object::Enable;

constexpr uint8_t tpmMajorVersion1 = 0x01;
constexpr uint8_t tpmMajorVersion2 = 0x02;

class Tpm :
    sdbusplus::server::object_t<trustedComponent, asset, Item, softwareversion,
                                enable, AssociationIntf>
{
  public:
    Tpm() = delete;
    ~Tpm() = default;
    Tpm(const Tpm&) = delete;
    Tpm& operator=(const Tpm&) = delete;
    Tpm(Tpm&&) = default;
    Tpm& operator=(Tpm&&) = default;

    Tpm(sdbusplus::asio::connection& bus, const std::string& objPath,
        const uint8_t tpmID, uint8_t* smbiosTableStorage,
        const std::string& motherboard) :
        sdbusplus::server::object_t<trustedComponent, asset, Item,
                                    softwareversion, enable, AssociationIntf>(
            bus, objPath.c_str()),
        bus(bus), tpmId(tpmID), storage(smbiosTableStorage),
        motherboardPath(motherboard), objectPath(objPath)
    {
        tpmInfoUpdate(smbiosTableStorage, motherboard);
    }

    void tpmInfoUpdate(uint8_t* smbiosTableStorage,
                       const std::string& motherboard);

    /** @brief Whether the host reports the TPM enabled. */
    bool isEnabled() const
    {
        return enabled();
    }

    /** @brief This TPM's component integrity object, or nullptr if it could
     *  not be published. */
    const TpmIntegrity* componentIntegrity() const
    {
        return integrity.get();
    }

    /** @brief The associations published on this TPM's object. */
    std::vector<std::tuple<std::string, std::string, std::string>>
        tpmAssociations() const
    {
        return associations();
    }

  private:
    /** @brief Report the TPM enabled or disabled by the host, on both of its
     *  objects. */
    void setEnabled(bool state)
    {
        enabled(state);
        if (integrity)
        {
            integrity->enabled(state);
        }
    }

    sdbusplus::asio::connection& bus;

    uint8_t tpmId;

    uint8_t* storage;

    std::string motherboardPath;

    std::string objectPath;

    struct TPMInfo
    {
        uint8_t type;
        uint8_t length;
        uint16_t handle;
        char vendor[4];
        uint8_t specMajor;
        uint8_t specMinor;
        uint32_t firmwareVersion1;
        uint32_t firmwareVersion2;
        uint8_t description;
        uint64_t characteristics;
        uint32_t oem;
    } __attribute__((packed));

    std::unique_ptr<TpmIntegrity> integrity;

    struct TPMVersionSpec1
    {
        uint8_t specMajor;
        uint8_t specMinor;
        uint8_t revMajor;
        uint8_t revMinor;
    } __attribute__((packed));

    struct TPMVersionSpec2
    {
        uint16_t revMinor;
        uint16_t revMajor;
    } __attribute__((packed));

    void tpmVendor(const struct TPMInfo* tpmInfo);
    void tpmFirmwareVersion(const struct TPMInfo* tpmInfo);
    void tpmDescription(const uint8_t positionNum, const uint8_t structLen,
                        uint8_t* dataIn);
};

} // namespace smbios

} // namespace phosphor
