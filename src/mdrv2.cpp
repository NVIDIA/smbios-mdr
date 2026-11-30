/*
// Copyright (c) 2018 Intel Corporation
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
*/

#include "mdrv2.hpp"

#include "pcieslot.hpp"

#include <sys/mman.h>

#include <phosphor-logging/elog-errors.hpp>
#include <sdbusplus/exception.hpp>
#include <xyz/openbmc_project/Smbios/MDR_V2/error.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <string_view>

namespace phosphor
{
namespace smbios
{

namespace
{

void appendDecimal(std::string& value, size_t index)
{
    std::array<char, std::numeric_limits<size_t>::digits10 + 1> digits{};
    const auto [ptr, ec] =
        std::to_chars(digits.data(), digits.data() + digits.size(), index);
    (void)ec;
    value.append(digits.data(), static_cast<size_t>(ptr - digits.data()));
}

} // namespace

const MDRV2::ProcessorModule* MDRV2::findProcessorModuleForCpu(
    const std::vector<ProcessorModule>& modules, size_t socket)
{
    if (modules.empty())
    {
        return nullptr;
    }

    const bool singleModule = modules.size() == 1;
    for (const auto& module : modules)
    {
        if (singleModule || (module.hasInstance && module.instance == socket))
        {
            return &module;
        }
    }

    return nullptr;
}

std::string MDRV2::indexedName(std::string_view prefix, size_t index)
{
    std::string value;
    value.reserve(prefix.size() + std::numeric_limits<size_t>::digits10 + 1);
    value.append(prefix);
    appendDecimal(value, index);
    return value;
}

std::string MDRV2::indexedName(std::string_view prefix, std::string_view infix,
                               size_t index)
{
    std::string value;
    value.reserve(prefix.size() + infix.size() +
                  std::numeric_limits<size_t>::digits10 + 1);
    value.append(prefix);
    value.append(infix);
    appendDecimal(value, index);
    return value;
}

std::string MDRV2::indexedChildPath(std::string_view parent,
                                    std::string_view prefix, size_t index)
{
    std::string value;
    value.reserve(parent.size() + 1 + prefix.size() +
                  std::numeric_limits<size_t>::digits10 + 1);
    value.append(parent);
    value.push_back('/');
    value.append(prefix);
    appendDecimal(value, index);
    return value;
}

std::string MDRV2::childPath(std::string_view parent, std::string_view child)
{
    std::string value;
    value.reserve(parent.size() + 1 + child.size());
    value.append(parent);
    value.push_back('/');
    value.append(child);
    return value;
}

std::string MDRV2::pcieObjectPath(const std::string& inventoryPath,
                                  const std::string& motherboardPath,
                                  unsigned int index)
{
    return getObjectPath(inventoryPath, motherboardPath, pcieSuffix, index);
}

std::string MDRV2::systemObjectPath(const std::string& inventoryPath)
{
    std::string path = inventoryPath;
    path += systemSuffix;
    return path;
}

void MDRV2::applyProcessorModulePath(
    const ProcessorModule& module, [[maybe_unused]] std::string& path,
    std::string& cpuContainerPath, [[maybe_unused]] size_t index)
{
#ifndef PLATFORM_PREFIX
#ifdef NVIDIA
    constexpr const char* cpuObjectPrefix = "CPU_";
#else
    constexpr const char* cpuObjectPrefix = "cpu";
#endif
    path = indexedChildPath(module.path, cpuObjectPrefix, index);
#endif
    cpuContainerPath = module.path;
}

std::string MDRV2::memoryObjectName(
    const std::vector<std::unique_ptr<Baseboard>>& baseboards,
    uint16_t memoryHandle, size_t index)
{
    std::string objName = indexedName("Memory_", index);

    for (const auto& baseboard : baseboards)
    {
        auto [found, indexOfType] = baseboard->findIndexOfType(memoryHandle);
        if (found)
        {
            objName =
                indexedName(baseboard->getName(), "_Memory_", indexOfType);
            break;
        }
    }

    return objName;
}

std::vector<uint8_t> MDRV2::getDirectoryInformation(uint8_t dirIndex)
{
    std::vector<uint8_t> responseDir;

    std::ifstream smbiosFile(smbiosFilePath, std::ios_base::binary);
    if (!smbiosFile.good())
    {
        lg2::error(
            "Read data from flash error - Open MDRV2 table file failure");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    if (dirIndex > smbiosDir.dirEntries)
    {
        responseDir.push_back(0);
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    responseDir.push_back(mdr2Version);
    responseDir.push_back(smbiosDir.dirVersion);
    uint8_t returnedEntries = smbiosDir.dirEntries - dirIndex;
    responseDir.push_back(returnedEntries);
    // remainingEntries is always zero here: returnedEntries is computed as
    // (dirEntries - dirIndex), so (dirIndex + returnedEntries) == dirEntries
    // and no entries remain after this response.
    responseDir.push_back(0);
    for (uint8_t index = dirIndex; index < smbiosDir.dirEntries; index++)
    {
        for (uint8_t indexId = 0; indexId < sizeof(DataIdStruct); indexId++)
        {
            responseDir.push_back(
                smbiosDir.dir[index].common.id.dataInfo[indexId]);
        }
    }

    return responseDir;
}

bool MDRV2::smbiosIsAvailForUpdate(uint8_t index)
{
    bool ret = false;
    if (index >= maxDirEntries)
    {
        return ret;
    }

    switch (smbiosDir.dir[index].stage)
    {
        case MDR2SMBIOSStatusEnum::mdr2Updating:
            ret = false;
            break;

        case MDR2SMBIOSStatusEnum::mdr2Init:
            // This *looks* like there should be a break statement here,
            // as the effects of the previous statement are a noop given
            // the following code that this falls through to.
            // We've elected not to change it, though, since it's been
            // this way since the old generation, and it would affect
            // the way the code functions.
            // If it ain't broke, don't fix it.

        case MDR2SMBIOSStatusEnum::mdr2Loaded:
        case MDR2SMBIOSStatusEnum::mdr2Updated:
            if (smbiosDir.dir[index].lock == MDR2DirLockEnum::mdr2DirLock)
            {
                ret = false;
            }
            else
            {
                ret = true;
            }
            break;

        default:
            break;
    }

    return ret;
}

std::vector<uint8_t> MDRV2::getDataOffer()
{
    std::vector<uint8_t> offer(sizeof(DataIdStruct));
    if (smbiosIsAvailForUpdate(0))
    {
        std::copy(smbiosDir.dir[0].common.id.dataInfo,
                  &smbiosDir.dir[0].common.id.dataInfo[16], offer.data());
    }
    else
    {
        lg2::error("smbios is not ready for update");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            UpdateInProgress();
    }
    return offer;
}

uint8_t MDRV2::smbiosValidFlag(uint8_t index)
{
    FlagStatus ret = FlagStatus::flagIsInvalid;
    MDR2SMBIOSStatusEnum stage = smbiosDir.dir[index].stage;
    MDR2DirLockEnum lock = smbiosDir.dir[index].lock;

    switch (stage)
    {
        case MDR2SMBIOSStatusEnum::mdr2Loaded:
        case MDR2SMBIOSStatusEnum::mdr2Updated:
            if (lock == MDR2DirLockEnum::mdr2DirLock)
            {
                ret = FlagStatus::flagIsLocked; // locked
            }
            else
            {
                ret = FlagStatus::flagIsValid; // valid
            }
            break;

        case MDR2SMBIOSStatusEnum::mdr2Updating:
        case MDR2SMBIOSStatusEnum::mdr2Init:
            ret = FlagStatus::flagIsInvalid; // invalid
            break;

        default:
            break;
    }

    return static_cast<uint8_t>(ret);
}

// If source variable size is 4 bytes (uint32_t) and destination is Vector type
// is 1 byte (uint8_t), then by using this API can copy data byte by byte. For
// Example copying data from smbiosDir.dir[idIndex].common.size and
// smbiosDir.dir[idIndex].common.timestamp to vector variable responseInfo
template <typename T>
void appendReversed(std::vector<uint8_t>& vector, const T& value)
{
    auto data = reinterpret_cast<const uint8_t*>(&value);
    std::reverse_copy(data, data + sizeof(value), std::back_inserter(vector));
}

std::vector<uint8_t> MDRV2::getDataInformation(uint8_t idIndex)
{
    std::vector<uint8_t> responseInfo;
    responseInfo.push_back(mdr2Version);

    if (idIndex >= maxDirEntries)
    {
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }

    for (uint8_t index = 0; index < sizeof(DataIdStruct); index++)
    {
        responseInfo.push_back(
            smbiosDir.dir[idIndex].common.id.dataInfo[index]);
    }

    responseInfo.push_back(smbiosValidFlag(idIndex));
    appendReversed(responseInfo, smbiosDir.dir[idIndex].common.size);
    responseInfo.push_back(smbiosDir.dir[idIndex].common.dataVersion);
    appendReversed(responseInfo, smbiosDir.dir[idIndex].common.timestamp);

    return responseInfo;
}

bool MDRV2::readDataFromFlash(MDRSMBIOSHeader* mdrHdr, uint8_t* data)
{
    if (mdrHdr == nullptr)
    {
        lg2::error("Read data from flash error - Invalid mdr header");
        return false;
    }
    if (data == nullptr)
    {
        lg2::error("Read data from flash error - Invalid data point");
        return false;
    }
    std::ifstream smbiosFile(smbiosFilePath, std::ios_base::binary);
    if (!smbiosFile.good())
    {
        lg2::error(
            "Read data from flash error - Open MDRV2 table file failure");
        return false;
    }
    smbiosFile.clear();
    smbiosFile.seekg(0, std::ios_base::end);
    size_t fileLength = smbiosFile.tellg();
    smbiosFile.seekg(0, std::ios_base::beg);
    if (fileLength < sizeof(MDRSMBIOSHeader))
    {
        lg2::error("MDR V2 file size is smaller than mdr header");
        return false;
    }
    smbiosFile.read(reinterpret_cast<char*>(mdrHdr), sizeof(MDRSMBIOSHeader));
    if (mdrHdr->dataSize > smbiosTableStorageSize)
    {
        lg2::error("Data size out of limitation");
        smbiosFile.close();
        return false;
    }
    fileLength -= sizeof(MDRSMBIOSHeader);
    if (fileLength < mdrHdr->dataSize)
    {
        smbiosFile.read(reinterpret_cast<char*>(data), fileLength);
    }
    else
    {
        smbiosFile.read(reinterpret_cast<char*>(data), mdrHdr->dataSize);
    }
    smbiosFile.close();
    return true;
}

bool MDRV2::sendDirectoryInformation(
    uint8_t dirVersion, uint8_t dirIndex, uint8_t returnedEntries,
    uint8_t remainingEntries, std::vector<uint8_t> dirEntry)
{
    bool terminate = false;
    if ((dirIndex >= maxDirEntries) || (returnedEntries < 1))
    {
        lg2::error("Send Dir info failed - input parameter invalid");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    // Reject writes that would overrun the fixed dir[] array (OOB write).
    if (static_cast<size_t>(dirIndex) + returnedEntries > maxDirEntries)
    {
        lg2::error("Send Dir info failed - entries exceed directory capacity");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    if ((static_cast<size_t>(returnedEntries) * sizeof(DataIdStruct)) !=
        dirEntry.size())
    {
        lg2::error("Directory size invalid");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    if (dirVersion == smbiosDir.dirVersion)
    {
        terminate = true;
    }
    else
    {
        if (remainingEntries > 0)
        {
            terminate = false;
        }
        else
        {
            terminate = true;
            smbiosDir.dirVersion = dirVersion;
        }
        uint8_t idIndex = dirIndex;
        smbiosDir.dirEntries = returnedEntries;

        uint8_t* pData = dirEntry.data();
        for (uint8_t index = 0; index < returnedEntries; index++)
        {
            auto data = reinterpret_cast<const DataIdStruct*>(pData);
            std::copy(data->dataInfo, data->dataInfo + sizeof(DataIdStruct),
                      smbiosDir.dir[idIndex + index].common.id.dataInfo);
            pData += sizeof(DataIdStruct);
        }
    }
    return terminate;
}

bool MDRV2::sendDataInformation(uint8_t idIndex, uint8_t /* flag */,
                                uint32_t dataLen, uint32_t dataVer,
                                uint32_t timeStamp)
{
    if (idIndex >= maxDirEntries)
    {
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidParameter();
    }
    static_assert((maxDirEntries & (maxDirEntries - 1)) == 0,
                  "maxDirEntries must be a power of two for the index mask");
    idIndex &= static_cast<uint8_t>(maxDirEntries - 1);

    auto& entry = smbiosDir.dir[idIndex].common;

    int entryChanged = 0;
    if (entry.dataSetSize != dataLen)
    {
        entryChanged++;
        entry.dataSetSize = dataLen;
    }

    if (entry.dataVersion != dataVer)
    {
        entryChanged++;
        entry.dataVersion = dataVer;
    }

    if (entry.timestamp != timeStamp)
    {
        entryChanged++;
        entry.timestamp = timeStamp;
    }
    if (entryChanged == 0)
    {
        return false;
    }
    return true;
}

int MDRV2::findIdIndex(std::vector<uint8_t> dataInfo)
{
    if (dataInfo.size() != sizeof(DataIdStruct))
    {
        lg2::error("Length of dataInfo invalid");
        throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::
            InvalidId();
    }
    std::array<uint8_t, 16> arrayDataInfo;

    std::copy(dataInfo.begin(), dataInfo.end(), arrayDataInfo.begin());

    for (size_t index = 0; index < smbiosDir.dirEntries; index++)
    {
        size_t info = 0;
        for (; info < arrayDataInfo.size(); info++)
        {
            if (arrayDataInfo[info] !=
                smbiosDir.dir[index].common.id.dataInfo[info])
            {
                break;
            }
        }
        if (info == arrayDataInfo.size())
        {
            return index;
        }
    }
    throw sdbusplus::xyz::openbmc_project::Smbios::MDR_V2::Error::InvalidId();
}

uint8_t MDRV2::directoryEntries(uint8_t value)
{
    std::ifstream smbiosFile(smbiosFilePath, std::ios_base::binary);
    if (!smbiosFile.good())
    {
        lg2::error(
            "Read data from flash error - Open MDRV2 table file failure");
        value = 0;
    }
    else
    {
        value = smbiosDir.dirEntries;
    }
    return sdbusplus::server::xyz::openbmc_project::smbios::MDRV2::
        directoryEntries(value);
}

void MDRV2::scheduleInventoryAnchorRetry()
{
    if (inventoryAnchorRetryPending || inventoryAnchorRetryExhausted)
    {
        return;
    }

    if (inventoryAnchorRetryCount >= inventoryAnchorRetryLimit)
    {
        inventoryAnchorRetryExhausted = true;
        lg2::error(
            "Inventory anchor {I} did not become ready after {A} retries; SMBIOS inventory remains unpublished",
            "I", smbiosInventoryPath, "A", inventoryAnchorRetryCount);
        return;
    }

    inventoryAnchorRetryPending = true;
    inventoryAnchorRetryTimer.expires_after(inventoryAnchorRetryInterval);
    inventoryAnchorRetryTimer.async_wait(
        std::bind_front(&MDRV2::onInventoryAnchorRetry, this));
}

void MDRV2::onInventoryAnchorRetry(boost::system::error_code ec)
{
    inventoryAnchorRetryPending = false;
    if (ec)
    {
        if (ec != boost::asio::error::operation_aborted)
        {
            lg2::error("Inventory anchor retry timer failed: {E}", "E",
                       ec.message());
        }
        return;
    }

    ++inventoryAnchorRetryCount;
    systemInfoUpdate();
}

#ifdef TPM_DBUS
void MDRV2::lookupConfiguredTpm()
{
    bus->async_method_call(
        [this](const boost::system::error_code& ec,
               const std::vector<std::string>& paths) {
            if (ec || paths.empty() || platformHasTpm)
            {
                return;
            }
            platformHasTpm = true;
            systemInfoUpdate();
        },
        mapperBusName, mapperPath, mapperInterface, "GetSubTreePaths",
        std::string(defaultInventoryPath), 0,
        std::vector<std::string>{tpmConfigInterface});
}

void MDRV2::updateTpms(const std::string& motherboard)
{
    size_t count = smbiosTableReceived
                       ? getTotalSmbiosEntries(tpmDeviceType).value_or(0)
                       : 0;
    // A declared TPM is kept while the host reports none; it then reports
    // itself disabled.
    if (count == 0 && platformHasTpm)
    {
        count = 1;
    }
    if (count < tpms.size())
    {
        tpms.resize(count);
    }

    uint8_t* table = smbiosTableReceived
                         ? smbiosDir.dir[smbiosDirIndex].dataStorage
                         : nullptr;
    for (size_t index = 0; index < count; index++)
    {
        if (index < tpms.size())
        {
            tpms[index]->tpmInfoUpdate(table, motherboard);
            continue;
        }
        std::string path =
            getObjectPath(smbiosInventoryPath, motherboard, tpmSuffix, index);
        tpms.emplace_back(std::make_unique<phosphor::smbios::Tpm>(
            *bus, path, static_cast<uint8_t>(index), table, motherboard));
    }
}
#endif // TPM_DBUS

void MDRV2::systemInfoUpdate()
{
#ifndef PUBLISH_INVENTORY
    // Inventory publication disabled at build time. Records are still
    // received/persisted and served via xyz.openbmc_project.Smbios.MDR_V2,
    // but no inventory objects are created under
    // /xyz/openbmc_project/inventory. Another service owns that subtree.
    return;
#else
    // By default, look for System interface on any system/board/* object
    std::string mapperAncestorPath = smbiosInventoryPath;
    std::string matchParentPath = smbiosInventoryPath + "/board/";
    bool requireExactMatch = false;
    bool requireChassisMatch = false;

    // If customized, look for System on only that custom object
    if (smbiosInventoryPath != defaultInventoryPath)
    {
        std::filesystem::path path(smbiosInventoryPath);

        // Search under parent to find exact match for self
        mapperAncestorPath = path.parent_path().string();
        matchParentPath = mapperAncestorPath;
        requireExactMatch = true;
    }
#ifdef CUSTOM_DBUS_PATH
    else
    {
        // custom-dbus-path relocates SMBIOS objects below the chassis. The
        // intended anchor implements both System and Chassis; requiring both
        // excludes early System_0 and BMC_0 objects during platform startup.
        matchParentPath = smbiosInventoryPath + "/chassis/";
        requireChassisMatch = true;
    }
#endif

    std::string motherboardPath;
    std::vector<std::string> desiredInterfaces{systemInterface};
    if (requireExactMatch)
    {
        desiredInterfaces.emplace_back(boardInterface);
    }

    try
    {
        auto getSubTreePaths = [this, &mapperAncestorPath](
                                   const std::vector<std::string>& interfaces) {
            auto method = bus->new_method_call(
                mapperBusName, mapperPath, mapperInterface, "GetSubTreePaths");
            method.append(mapperAncestorPath);
            method.append(0);
            method.append(interfaces);

            std::vector<std::string> result;
            sdbusplus::message_t reply = bus->call(method);
            reply.read(result);
            return result;
        };

        std::vector<std::string> paths = getSubTreePaths(desiredInterfaces);
        std::vector<std::string> chassisPaths;
        if (requireChassisMatch)
        {
            chassisPaths = getSubTreePaths({chassisInterface});
        }

        size_t pathsCount = paths.size();
        for (size_t i = 0; i < pathsCount; ++i)
        {
            if (requireExactMatch && (paths[i] != smbiosInventoryPath))
            {
                continue;
            }

            if (requireChassisMatch &&
                std::find(chassisPaths.begin(), chassisPaths.end(), paths[i]) ==
                    chassisPaths.end())
            {
                continue;
            }

            motherboardPath = std::move(paths[i]);
            break;
        }
    }
    catch (const sdbusplus::exception_t& e)
    {
        lg2::error(
            "Exception while trying to find Inventory anchor object for SMBIOS content {I}: {E}",
            "I", smbiosInventoryPath, "E", e.what());
        lg2::error("Failed to query system motherboard: {ERROR}", "ERROR",
                   e.what());
    }

    if (motherboardPath.empty())
    {
        if (!motherboardConfigMatch)
        {
            lg2::info(
                "Inventory anchor {I} is not ready; waiting before publishing SMBIOS inventory",
                "I", smbiosInventoryPath);
            motherboardConfigMatch = std::make_unique<sdbusplus::match>(
                *bus,
                sdbusplus::match_rules::interfacesAdded() +
                    sdbusplus::match_rules::argNpath(0, matchParentPath),
                [this, requireExactMatch,
                 requireChassisMatch](sdbusplus::message_t& msg) {
                    sdbusplus::object_path objectName;
                    boost::container::flat_map<
                        std::string,
                        boost::container::flat_map<
                            std::string, std::variant<std::string, uint64_t>>>
                        msgData;
                    msg.read(objectName, msgData);
                    if (motherboardConfigMatches(msgData, requireExactMatch,
                                                 requireChassisMatch))
                    {
                        // Object Mapper may receive the new interface after
                        // this signal. Schedule a retry after returning from
                        // this callback so it can safely retire the match.
                        if (inventoryAnchorRetryExhausted)
                        {
                            inventoryAnchorRetryCount = 0;
                            inventoryAnchorRetryExhausted = false;
                        }
                        scheduleInventoryAnchorRetry();
                    }
                });
        }
        // Wait for the configured inventory anchor instead of publishing at
        // the fallback motherboard path.
        scheduleInventoryAnchorRetry();
        return;
    }
    else
    {
        // This match only waits for the initial anchor. Later chassis
        // announcements must not rebuild already published SMBIOS objects.
        motherboardConfigMatch.reset();
        (void)inventoryAnchorRetryTimer.cancel();
        inventoryAnchorRetryPending = false;
        inventoryAnchorRetryCount = 0;
        inventoryAnchorRetryExhausted = false;
#ifdef ASSOC_TRIM_PATH
        // When enabled, chop off last component of motherboardPath, to trim one
        // layer, so that associations are built to the underlying chassis
        // itself, not the system boards in the chassis. This is for
        // compatibility with traditional systems which only have one
        // motherboard per chassis.
        std::filesystem::path foundPath(motherboardPath);
        motherboardPath = foundPath.parent_path().string();
#endif

        lg2::info("Found Inventory anchor object for SMBIOS content {I}: {M}",
                  "I", smbiosInventoryPath, "M", motherboardPath);
    }

    lg2::info("Using Inventory anchor object for SMBIOS content {I}: {M}", "I",
              smbiosInventoryPath, "M", motherboardPath);

    // Get ProcessorModule inventories
    std::vector<ProcessorModule> modules;
    std::vector<std::pair<
        std::string,
        std::vector<std::pair<std::string, std::vector<std::string>>>>>
        response;
    sdbusplus::message_t findProcModuleMethod =
        bus->new_method_call("xyz.openbmc_project.ObjectMapper",
                             "/xyz/openbmc_project/object_mapper",
                             "xyz.openbmc_project.ObjectMapper", "GetSubTree");
    findProcModuleMethod.append(
        "/xyz/openbmc_project/inventory", 0,
        std::vector<std::string>(
            {"xyz.openbmc_project.Inventory.Item.ProcessorModule"}));
    try
    {
        sdbusplus::message_t reply = bus->call(findProcModuleMethod);
        reply.read(response);
    }
    catch (const sdbusplus::exception_t& e)
    {
        phosphor::logging::log<phosphor::logging::level::ERR>(
            "Failed to query ProcessorModule",
            phosphor::logging::entry("ERROR=%s", e.what()));
    }
    for (auto& [path, services] : response)
    {
        // Insert the path with an empty instance number first.
        modules.push_back({path, false, 0});
        auto& module = modules.back();
        for (auto& [service, interfaces] : services)
        {
            for (auto& interface : interfaces)
            {
                if (interface ==
                    "xyz.openbmc_project.Inventory.Decorator.Instance")
                {
                    std::variant<uint64_t> instanceNumber;
                    sdbusplus::message_t getInstanceMethod =
                        bus->new_method_call(service.c_str(), path.c_str(),
                                             "org.freedesktop.DBus.Properties",
                                             "Get");
                    getInstanceMethod.append(interface, "InstanceNumber");
                    try
                    {
                        sdbusplus::message_t reply =
                            bus->call(getInstanceMethod);
                        reply.read(instanceNumber);
                        // Update the instance number.
                        module.instance = std::get<uint64_t>(instanceNumber);
                        module.hasInstance = true;
                    }
                    catch (const sdbusplus::exception_t& e)
                    {
                        phosphor::logging::log<phosphor::logging::level::ERR>(
                            "Failed to query instanceNumber",
                            phosphor::logging::entry("ERROR=%s", e.what()));
                    }
                    break;
                }
            }
        }
    }

    std::optional<size_t> num;

#ifdef PROCMOD_DBUS
    int processorModuleIndex = 0;
    baseboards.clear();
    num = getTotalSmbiosEntries(baseboardType);
    if (!num)
    {
        phosphor::logging::log<phosphor::logging::level::ERR>(
            "get total num failed");
        return;
    }
    for (size_t index = 0; index < *num; index++)
    {
        using enum phosphor::smbios::Baseboard::BoardType;
        baseboards.emplace_back(std::make_unique<phosphor::smbios::Baseboard>(
            index, smbiosDir.dir[smbiosDirIndex].dataStorage));
        auto& baseboard = baseboards.back();
        switch (baseboard->getType())
        {
            case ProcessorModule:
            case ProcesssorMemoryModule:
            case ProcessorIoModule:
                baseboard->setName("ProcessorModule_" +
                                   std::to_string(processorModuleIndex++));
                break;
            default:
                break;
        }
    }
#endif

#ifdef CPU_DBUS
    cpus.clear();
    num = getTotalSmbiosEntries(processorsType);
    if (!num)
    {
        lg2::error("get cpu total slot failed");
        return;
    }

    for (unsigned int index = 0; index < *num; index++)
    {
        std::string path = indexedName(cpuPath, index);
        std::string cpuContainerPath = motherboardPath;

        // customize path if we know the socket number
        auto dataPtr = getSMBIOSTypeIndexPtr(
            smbiosDir.dir[smbiosDirIndex].dataStorage, processorsType, index, 0,
            smbiosDir.dir[smbiosDirIndex].dataStorage + smbiosTableStorageSize);
        auto [found, socket, chip] = Cpu::socketChipNumber(
            dataPtr,
            smbiosDir.dir[smbiosDirIndex].dataStorage + smbiosTableStorageSize);
        if (found && modules.size())
        {
            const ProcessorModule* module =
                findProcessorModuleForCpu(modules, socket);
            if (module != nullptr)
            {
                // make the cpu under socket path
                applyProcessorModulePath(*module, path, cpuContainerPath,
                                         index);
            }
        }

        std::string decoratePath = decorateName(path);
        cpus.emplace_back(std::make_unique<phosphor::smbios::Cpu>(
            *bus, path, index, smbiosDir.dir[smbiosDirIndex].dataStorage,
            cpuContainerPath, decoratePath));
    }
#endif

#ifdef DIMM_DBUS
    dimms.clear();
    num = getTotalSmbiosEntries(memoryDeviceType);
    if (!num)
    {
        lg2::error("get dimm total slot failed");
        return;
    }

    for (unsigned int index = 0; index < *num; index++)
    {
        // Rename the object if it's contaned by a board
        uint8_t* dataIn = smbiosDir.dir[smbiosDirIndex].dataStorage;
        dataIn = getSMBIOSTypeIndexPtr(dataIn, memoryDeviceType, index,
                                       sizeof(struct StructureHeader),
                                       dataIn + smbiosTableStorageSize);
        if (dataIn == nullptr)
        {
            continue;
        }
        auto memoryHeader = reinterpret_cast<struct StructureHeader*>(dataIn);
        std::string objName =
            memoryObjectName(baseboards, memoryHeader->handle, index);

        std::string path = childPath(dimmPath, objName);
        dimms.emplace_back(std::make_unique<phosphor::smbios::Dimm>(
            *bus, path, index, smbiosDir.dir[smbiosDirIndex].dataStorage,
            motherboardPath));
    }
#endif

    pcies.clear();
    num = getTotalSmbiosEntries(systemSlots);
    if (!num)
    {
        lg2::error("get pcie total slot failed");
        return;
    }

    for (unsigned int index = 0; index < *num; index++)
    {
        std::string path =
            pcieObjectPath(smbiosInventoryPath, motherboardPath, index);
        pcies.emplace_back(std::make_unique<phosphor::smbios::Pcie>(
            *bus, path, index, smbiosDir.dir[smbiosDirIndex].dataStorage,
            motherboardPath));
    }

#ifdef PCIE_DEVICE_DBUS
    if (*num < pcieDevices.size())
    {
        pcieDevices.resize(*num);
    }

    for (unsigned int index = 0; index < *num; index++)
    {
        std::string devicePath = getObjectPath(
            smbiosInventoryPath, motherboardPath, pcieDeviceSuffix, index);
        std::string slotPath = getObjectPath(
            smbiosInventoryPath, motherboardPath, pcieSuffix, index);

        if (index + 1 > pcieDevices.size())
        {
            pcieDevices.emplace_back(
                std::make_unique<phosphor::smbios::PcieDevice>(
                    *bus, devicePath, index,
                    smbiosDir.dir[smbiosDirIndex].dataStorage, motherboardPath,
                    slotPath));
        }
        else
        {
            pcieDevices[index]->pcieDeviceInfoUpdate(
                smbiosDir.dir[smbiosDirIndex].dataStorage, motherboardPath,
                slotPath);
        }
    }
#endif

#ifdef TPM_DBUS
    updateTpms(motherboardPath);
#endif

#ifdef FIRMWARE_INVENTORY_DBUS

    auto existingVersionPaths = utils::getExistingVersionPaths(*bus);
    num = getTotalSmbiosEntries(firmwareInventoryInformationType);
    if (!num)
    {
        lg2::error("get firmware inventory failed");
        existingVersionPaths.clear();
        return;
    }

    // In case the new size is smaller than old, trim the vector
    if (*num < firmwareCollection.size())
    {
        firmwareCollection.resize(*num);
    }
    for (unsigned int index = 0; index < *num; index++)
    {
        auto path = FirmwareInventory::checkAndCreateFirmwarePath(
            smbiosDir.dir[smbiosDirIndex].dataStorage, index,
            existingVersionPaths);
        if (path.empty())
        {
            continue;
        }
        firmwareCollection.emplace_back(
            std::make_unique<phosphor::smbios::FirmwareInventory>(
                *bus, path, index, smbiosDir.dir[smbiosDirIndex].dataStorage));
    }

#endif

    system.reset();
    system = std::make_unique<System>(
        bus, systemObjectPath(smbiosInventoryPath),
        smbiosDir.dir[smbiosDirIndex].dataStorage, smbiosFilePath);
#endif // PUBLISH_INVENTORY
}

std::optional<size_t> MDRV2::getTotalSmbiosEntries(uint8_t smbiosType)
{
    uint8_t* dataIn = smbiosDir.dir[smbiosDirIndex].dataStorage;
    size_t num = 0;

    if (dataIn == nullptr)
    {
        lg2::error("Failed to get SMBIOS entries for type {TYPE}", "TYPE",
                   smbiosType);
        return std::nullopt;
    }

    const uint8_t* dataEnd = dataIn + smbiosTableStorageSize;

    while (1)
    {
        dataIn = getSMBIOSTypePtr(dataIn, smbiosType, 0, dataEnd);
        if (dataIn == nullptr)
        {
            break;
        }

        // Special handling for PCIe slots
        if (smbiosType == systemSlots)
        {
            if (dataIn + 5 >= dataEnd)
            {
                break;
            }
            if (pcieSmbiosType.find(*(dataIn + 5)) != pcieSmbiosType.end())
            {
                num++;
            }
        }
        else
        {
            num++;
        }
        if (num >= limitEntryLen)
        {
            break;
        }
        dataIn = smbiosNextPtr(dataIn, dataEnd);
        if (dataIn == nullptr)
        {
            break;
        }
    }
    return num;
}

bool MDRV2::checkSMBIOSVersion(uint8_t* dataIn)
{
    const auto* dataBegin = reinterpret_cast<const char*>(dataIn);
    const auto* dataEnd = dataBegin + smbiosTableStorageSize;

    auto it = std::search(dataBegin, dataEnd, anchorString21.begin(),
                          anchorString21.end());
    bool smbios21Found = it != dataEnd;
    if (!smbios21Found)
    {
        lg2::info("SMBIOS 2.1 Anchor String not found. Looking for SMBIOS 3.0");
        it = std::search(dataBegin, dataEnd, anchorString30.begin(),
                         anchorString30.end());
        if (it == dataEnd)
        {
            lg2::error("SMBIOS 2.1 and 3.0 Anchor Strings not found");
            return false;
        }
    }

    size_t pos = static_cast<size_t>(std::distance(dataBegin, it));
    size_t length = smbiosTableStorageSize - pos;
    uint8_t foundMajorVersion;
    uint8_t foundMinorVersion;

    if (smbios21Found)
    {
        if (length < sizeof(EntryPointStructure21))
        {
            lg2::error("Invalid entry point structure for SMBIOS 2.1");
            return false;
        }

        auto epStructure =
            reinterpret_cast<const EntryPointStructure21*>(&dataIn[pos]);
        foundMajorVersion = epStructure->smbiosVersion.majorVersion;
        foundMinorVersion = epStructure->smbiosVersion.minorVersion;
    }
    else
    {
        if (length < sizeof(EntryPointStructure30))
        {
            lg2::error("Invalid entry point structure for SMBIOS 3.0");
            return false;
        }

        auto epStructure =
            reinterpret_cast<const EntryPointStructure30*>(&dataIn[pos]);
        foundMajorVersion = epStructure->smbiosVersion.majorVersion;
        foundMinorVersion = epStructure->smbiosVersion.minorVersion;
    }
    lg2::info("SMBIOS VERSION - {MAJOR}.{MINOR}", "MAJOR", foundMajorVersion,
              "MINOR", foundMinorVersion);

    auto itr = std::find_if(
        std::begin(supportedSMBIOSVersions), std::end(supportedSMBIOSVersions),
        [&](SMBIOSVersion versionItr) {
            return versionItr.majorVersion == foundMajorVersion &&
                   versionItr.minorVersion == foundMinorVersion;
        });
    if (itr == std::end(supportedSMBIOSVersions))
    {
        lg2::error("Unsupported SMBIOS table version");
        return false;
    }
    return true;
}

bool MDRV2::agentSynchronizeData()
{
    struct MDRSMBIOSHeader mdr2SMBIOS;
    std::fill_n(smbiosDir.dir[smbiosDirIndex].dataStorage,
                smbiosTableStorageSize, 0);
    bool status = readDataFromFlash(&mdr2SMBIOS,
                                    smbiosDir.dir[smbiosDirIndex].dataStorage);
    if (!status)
    {
        lg2::error("agent data sync failed - read data from flash failed");
        return false;
    }

    if (!checkSMBIOSVersion(smbiosDir.dir[smbiosDirIndex].dataStorage))
    {
        lg2::error("Unsupported SMBIOS table version");
        return false;
    }

    // Reject a declared data extent larger than the backing storage.
    if (mdr2SMBIOS.dataSize > smbiosTableStorageSize)
    {
        lg2::error("SMBIOS data size exceeds storage capacity");
        return false;
    }

    smbiosTableReceived = true;

    if (0 == static_cast<uint8_t>(sdbusplus::server::xyz::openbmc_project::
                                      smbios::MDRV2::directoryEntries()))
    {
        directoryEntries(smbiosDir.dirEntries);
    }

    // Defer systemInfoUpdate() so AgentSynchronizeData returns quickly and the
    // IPMI blob commit ACKs within the host SSIF read window (nvbug 4165354).
    // Re-land of bef2c6f, dropped by the 25.09 upstream-sync merge ae27d59.
    std::chrono::microseconds usec(defaultTimeout);
    timer.expires_after(usec);
    timer.async_wait([this](boost::system::error_code ec) {
        if (ec)
        {
            lg2::error("Timer Error!");
            return;
        }
        systemInfoUpdate();
    });
    smbiosDir.dir[smbiosDirIndex].common.dataVersion = mdr2SMBIOS.dirVer;
    smbiosDir.dir[smbiosDirIndex].common.timestamp = mdr2SMBIOS.timestamp;
    smbiosDir.dir[smbiosDirIndex].common.size = mdr2SMBIOS.dataSize;
    smbiosDir.dir[smbiosDirIndex].stage = MDR2SMBIOSStatusEnum::mdr2Loaded;
    smbiosDir.dir[smbiosDirIndex].lock = MDR2DirLockEnum::mdr2DirUnlock;

    return true;
}

std::vector<uint32_t> MDRV2::synchronizeDirectoryCommonData(uint8_t idIndex,
                                                            uint32_t size)
{
    std::chrono::microseconds usec(
        defaultTimeout); // default lock time out is 2s
    std::vector<uint32_t> result;
    smbiosDir.dir[idIndex].common.size = size;
    result.push_back(smbiosDir.dir[idIndex].common.dataSetSize);
    result.push_back(smbiosDir.dir[idIndex].common.dataVersion);
    result.push_back(smbiosDir.dir[idIndex].common.timestamp);

    timer.expires_after(usec);
    timer.async_wait([this](boost::system::error_code ec) {
        if (ec)
        {
            lg2::error("Timer Error!");
            return;
        }
        agentSynchronizeData();
    });
    return result;
}

std::vector<boost::container::flat_map<std::string, RecordVariant>>
    MDRV2::getRecordType(size_t type)
{
    std::vector<boost::container::flat_map<std::string, RecordVariant>> ret;
    if (type == memoryDeviceType)
    {
        uint8_t* dataIn = smbiosDir.dir[smbiosDirIndex].dataStorage;

        if (dataIn == nullptr)
        {
            throw std::runtime_error("Data not populated");
        }

        // Real end of the fixed backing buffer; bounds the reads below.
        const uint8_t* dataEnd = dataIn + smbiosTableStorageSize;

        do
        {
            dataIn = getSMBIOSTypePtr(dataIn, memoryDeviceType,
                                      sizeof(MemoryInfo), dataEnd);
            if (dataIn == nullptr)
            {
                break;
            }
            boost::container::flat_map<std::string, RecordVariant>& record =
                ret.emplace_back();

            auto memoryInfo = reinterpret_cast<MemoryInfo*>(dataIn);

            record["Type"] = memoryInfo->type;
            record["Length"] = memoryInfo->length;
            record["Handle"] = uint16_t(memoryInfo->handle);
            record["Physical Memory Array Handle"] =
                uint16_t(memoryInfo->phyArrayHandle);
            record["Memory Error Information Handle"] =
                uint16_t(memoryInfo->errInfoHandle);
            record["Total Width"] = uint16_t(memoryInfo->totalWidth);
            record["Data Width"] = uint16_t(memoryInfo->dataWidth);
            record["Size"] = uint16_t(memoryInfo->size);
            record["Form Factor"] = memoryInfo->formFactor;
            record["Device Set"] = memoryInfo->deviceSet;
            record["Device Locator"] = positionToString(
                memoryInfo->deviceLocator, memoryInfo->length, dataIn, dataEnd);
            record["Bank Locator"] = positionToString(
                memoryInfo->bankLocator, memoryInfo->length, dataIn, dataEnd);
            record["Memory Type"] = memoryInfo->memoryType;
            record["Type Detail"] = uint16_t(memoryInfo->typeDetail);
            record["Speed"] = uint16_t(memoryInfo->speed);
            record["Manufacturer"] = positionToString(
                memoryInfo->manufacturer, memoryInfo->length, dataIn, dataEnd);
            record["Serial Number"] = positionToString(
                memoryInfo->serialNum, memoryInfo->length, dataIn, dataEnd);
            record["Asset Tag"] = positionToString(
                memoryInfo->assetTag, memoryInfo->length, dataIn, dataEnd);
            record["Part Number"] = positionToString(
                memoryInfo->partNum, memoryInfo->length, dataIn, dataEnd);
            record["Attributes"] = uint32_t(memoryInfo->attributes);
            record["Extended Size"] = uint32_t(memoryInfo->extendedSize);
            record["Configured Memory Speed"] =
                uint32_t(memoryInfo->confClockSpeed);
            record["Minimum voltage"] = uint16_t(memoryInfo->minimumVoltage);
            record["Maximum voltage"] = uint16_t(memoryInfo->maximumVoltage);
            record["Configured voltage"] =
                uint16_t(memoryInfo->configuredVoltage);
            record["Memory Technology"] = memoryInfo->memoryTechnology;
            record["Memory Operating Mode Capability"] =
                uint16_t(memoryInfo->memoryOperatingModeCap);
            record["Firmware Version"] = memoryInfo->firwareVersion;
            record["Module Manufacturer ID"] =
                uint16_t(memoryInfo->modelManufId);
            record["Module Product ID"] = uint16_t(memoryInfo->modelProdId);
            record["Memory Subsystem Controller Manufacturer ID"] =
                uint16_t(memoryInfo->memSubConManufId);
            record["Memory Subsystem Controller Product Id"] =
                uint16_t(memoryInfo->memSubConProdId);
            record["Non-volatile Size"] = uint64_t(memoryInfo->nvSize);
            record["Volatile Size"] = uint64_t(memoryInfo->volatileSize);
            record["Cache Size"] = uint64_t(memoryInfo->cacheSize);
            record["Logical Size"] = uint64_t(memoryInfo->logicalSize);
        } while ((dataIn = smbiosNextPtr(dataIn, dataEnd)) != nullptr);

        return ret;
    }

    throw std::invalid_argument("Invalid record type");
    return ret;
}

} // namespace smbios
} // namespace phosphor
