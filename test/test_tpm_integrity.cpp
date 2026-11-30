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
#include "test_mock_helpers.hpp"

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wkeyword-macro"
#endif
#define private public
#include "tpm_integrity.hpp"
#undef private
#ifdef __clang__
#pragma clang diagnostic pop
#endif

#include <unistd.h>

#include <boost/asio/steady_timer.hpp>
#include <sdbusplus/asio/object_server.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

using namespace phosphor::smbios;
using namespace phosphor::smbios::test;

namespace
{

using InvalidArgument =
    sdbusplus::xyz::openbmc_project::Common::Error::InvalidArgument;
using InternalFailure =
    sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure;

constexpr const char* tpmId = "TPM_T";
constexpr const char* inventory =
    "/xyz/openbmc_project/inventory/system/chassis/motherboard/TPM_T";
constexpr const char* systemPath = "/xyz/openbmc_project/inventory/system";

MeasurementEntry entry(uint32_t pcr, const std::string& algorithm,
                       size_t digestLength)
{
    return {{"Pcr", pcr},
            {"HashAlgorithm", algorithm},
            {"Digest",
             std::vector<uint8_t>(digestLength, static_cast<uint8_t>(pcr))}};
}

/** PCR 0-7 over the SHA256 and SHA384 banks, as SBIOS sends them. */
MeasurementList validSet()
{
    MeasurementList set;
    for (uint32_t pcr = 0; pcr < 8; ++pcr)
    {
        set.push_back(entry(pcr, "SHA256", 32));
        set.push_back(entry(pcr, "SHA384", 48));
    }
    return set;
}

bool hasAssociation(const TpmIntegrity& integrity, const std::string& forward,
                    const std::string& endpoint)
{
    return std::ranges::any_of(integrity.associations(), [&](const auto& a) {
        return std::get<0>(a) == forward && std::get<2>(a) == endpoint;
    });
}

} // namespace

TEST(TpmIntegrityValidate, AcceptsFullSet)
{
    EXPECT_EQ(validateMeasurements(validSet()), std::nullopt);
}

TEST(TpmIntegrityValidate, IgnoresExtraKeys)
{
    MeasurementList set = validSet();
    set[0]["Updated"] = uint64_t{5};
    set[0]["Other"] = std::string("x");
    EXPECT_EQ(validateMeasurements(set), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsTooManyEntries)
{
    MeasurementList set(maxMeasurementEntries + 1, entry(0, "SHA256", 32));
    EXPECT_NE(validateMeasurements(set), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsMissingField)
{
    MeasurementList set = validSet();
    set[3].erase("Digest");
    EXPECT_NE(validateMeasurements(set), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsEachMissingField)
{
    for (const char* key : {"Pcr", "HashAlgorithm"})
    {
        MeasurementList set = validSet();
        set[3].erase(key);
        EXPECT_NE(validateMeasurements(set), std::nullopt) << key;
    }
}

TEST(TpmIntegrityValidate, RejectsWrongFieldType)
{
    MeasurementList set = validSet();
    set[3]["Pcr"] = std::string("3");
    EXPECT_NE(validateMeasurements(set), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsPcrAbove23)
{
    EXPECT_NE(validateMeasurements({entry(24, "SHA256", 32)}), std::nullopt);
    EXPECT_EQ(validateMeasurements({entry(23, "SHA256", 32)}), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsUnknownAlgorithm)
{
    EXPECT_NE(validateMeasurements({entry(0, "MD5", 16)}), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsWrongDigestLength)
{
    EXPECT_NE(validateMeasurements({entry(0, "SHA384", 32)}), std::nullopt);
}

TEST(TpmIntegrityValidate, RejectsDuplicatePair)
{
    EXPECT_NE(
        validateMeasurements({entry(0, "SHA256", 32), entry(0, "SHA256", 32)}),
        std::nullopt);
    EXPECT_EQ(
        validateMeasurements({entry(0, "SHA256", 32), entry(0, "SHA384", 48)}),
        std::nullopt);
}

class TpmIntegrityTest : public TestFixtureBase
{
  protected:
    std::filesystem::path dir;

    void SetUp() override
    {
        TestFixtureBase::SetUp();
        dir = std::filesystem::temp_directory_path() /
              ("tpm_integrity_test_" + std::to_string(getpid()) + "_" +
               ::testing::UnitTest::GetInstance()->current_test_info()->name());
        std::filesystem::remove_all(dir);
    }

    /** @brief Deliver pending D-Bus replies so their handlers are freed. */
    void TearDown() override
    {
        runFor(std::chrono::milliseconds(100));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        TestFixtureBase::TearDown();
    }

    std::unique_ptr<TpmIntegrity> make()
    {
        return std::make_unique<TpmIntegrity>(*conn, tpmId, inventory,
                                              systemPath, dir);
    }

    void runFor(std::chrono::milliseconds duration)
    {
        boost::asio::steady_timer stop(*io, duration);
        stop.async_wait([this](const boost::system::error_code&) {
            io->stop();
        });
        io->restart();
        io->run();
    }
};

TEST_F(TpmIntegrityTest, PublishesTypeAndLinks)
{
    auto integrity = make();
    EXPECT_EQ(integrity->type(),
              ComponentIntegrityIntf::SecurityTechnologyType::TPM);
    EXPECT_TRUE(hasAssociation(*integrity, "reporting", inventory));
    EXPECT_TRUE(hasAssociation(*integrity, "authenticating", systemPath));
    EXPECT_TRUE(integrity->measurements().empty());
}

TEST_F(TpmIntegrityTest, UpdateSetsVersionAndRelinksSystem)
{
    auto integrity = make();
    integrity->update("/xyz/openbmc_project/inventory/other", "2.0");
    EXPECT_EQ(integrity->typeVersion(), "2.0");
    EXPECT_TRUE(hasAssociation(*integrity, "authenticating",
                               "/xyz/openbmc_project/inventory/other"));
    EXPECT_FALSE(hasAssociation(*integrity, "authenticating", systemPath));
}

TEST_F(TpmIntegrityTest, UpdateMeasurementsStoresAndStampsSet)
{
    auto integrity = make();
    integrity->updateMeasurements(validSet());

    ASSERT_EQ(integrity->measurements().size(), 16u);
    EXPECT_GT(integrity->lastUpdated(), 0u);
    for (const auto& e : integrity->measurements())
    {
        const auto* updated = std::get_if<uint64_t>(&e.at("Updated"));
        ASSERT_NE(updated, nullptr);
        EXPECT_EQ(*updated, integrity->lastUpdated());
    }
    EXPECT_TRUE(std::filesystem::exists(integrity->storeFile()));
}

TEST_F(TpmIntegrityTest, InvalidSetThrowsAndKeepsPrevious)
{
    auto integrity = make();
    integrity->updateMeasurements(validSet());
    const auto before = integrity->lastUpdated();

    EXPECT_THROW(integrity->updateMeasurements({entry(24, "SHA256", 32)}),
                 InvalidArgument);
    EXPECT_EQ(integrity->measurements().size(), 16u);
    EXPECT_EQ(integrity->lastUpdated(), before);
}

TEST_F(TpmIntegrityTest, SaveFailureThrowsAndKeepsPrevious)
{
    // A regular file where the store directory should be.
    std::filesystem::create_directories(dir.parent_path());
    std::ofstream(dir) << "not a directory";
    auto integrity = std::make_unique<TpmIntegrity>(*conn, tpmId, inventory,
                                                    systemPath, dir / "sub");

    EXPECT_THROW(integrity->updateMeasurements(validSet()), InternalFailure);
    EXPECT_TRUE(integrity->measurements().empty());
    std::filesystem::remove(dir);
}

TEST_F(TpmIntegrityTest, SetSurvivesRestart)
{
    uint64_t saved = 0;
    {
        auto integrity = make();
        integrity->updateMeasurements(validSet());
        saved = integrity->lastUpdated();
    }

    auto restored = make();
    ASSERT_EQ(restored->measurements().size(), 16u);
    EXPECT_EQ(restored->lastUpdated(), saved);
    EXPECT_EQ(validateMeasurements(restored->measurements()), std::nullopt);
    const MeasurementEntry first = restored->measurements().front();
    EXPECT_EQ(std::get<std::vector<uint8_t>>(first.at("Digest")).size(), 32u);
    EXPECT_EQ(std::get<uint64_t>(first.at("Updated")), saved);
}

TEST_F(TpmIntegrityTest, CorruptStoreIgnored)
{
    std::filesystem::create_directories(dir);
    {
        auto integrity = make();
        std::ofstream(integrity->storeFile()) << "{ not json";
    }
    auto restored = make();
    EXPECT_TRUE(restored->measurements().empty());
}

TEST_F(TpmIntegrityTest, InvalidStoredSetIgnored)
{
    std::filesystem::create_directories(dir);
    {
        auto integrity = make();
        // Well formed, but PCR 24 is out of range.
        std::string digest;
        for (int i = 0; i < 32; ++i)
        {
            digest += (i == 0 ? "0" : ",0");
        }
        std::ofstream(integrity->storeFile())
            << R"({"LastUpdated": 1, "Measurements": [)"
            << R"({"Pcr": 24, "HashAlgorithm": "SHA256", "Digest": [)" << digest
            << "]}]}";
    }
    auto restored = make();
    EXPECT_TRUE(restored->measurements().empty());
}

TEST_F(TpmIntegrityTest, UnreachableCertManagerKeepsLinks)
{
    auto integrity = make();
    integrity->certPaths = {"/xyz/openbmc_project/certs/tpm/TPM_T/1"};
    integrity->refreshAssociations();

    integrity->refreshCertificates("xyz.openbmc_project.Test.NoSuchService");
    runFor(std::chrono::milliseconds(500));

    EXPECT_EQ(integrity->certPaths.size(), 1u);
    EXPECT_TRUE(hasAssociation(*integrity, "responder_identitified_by",
                               "/xyz/openbmc_project/certs/tpm/TPM_T/1"));
}

// Certificates among the certificate manager's objects are linked; other
// objects are not, and certificates that go away are unlinked.
TEST_F(TpmIntegrityTest, ApplyCertificatesFollowsManager)
{
    const std::string manager = "/xyz/openbmc_project/certs/tpm/TPM_T";
    TpmIntegrity::CertObjects objects;
    objects[sdbusplus::object_path(manager + "/1")]
           ["xyz.openbmc_project.Certs.Certificate"]["CertificateString"] =
               std::string("PEM");
    objects[sdbusplus::object_path(manager + "/csr")]
           ["xyz.openbmc_project.Certs.CSR"] = {};

    auto integrity = make();
    integrity->applyCertificates(objects);
    EXPECT_TRUE(hasAssociation(*integrity, "responder_identitified_by",
                               manager + "/1"));
    EXPECT_FALSE(hasAssociation(*integrity, "responder_identitified_by",
                                manager + "/csr"));
    // The other links stay.
    EXPECT_TRUE(hasAssociation(*integrity, "reporting", inventory));

    integrity->applyCertificates({});
    EXPECT_TRUE(integrity->certPaths.empty());
    EXPECT_FALSE(hasAssociation(*integrity, "responder_identitified_by",
                                manager + "/1"));
}

// A certificate added under the TPM's certificate manager is linked once the
// manager announces it.
TEST_F(TpmIntegrityTest, CertManagerSignalLinksCertificate)
{
    auto integrity = make();
    const std::string manager = std::string(tpmCertRoot) + "/" + tpmId;

    auto managerConn = std::make_shared<sdbusplus::asio::connection>(
        *io, sdbusplus::bus::new_bus());
    sdbusplus::asio::object_server server(managerConn, true);
    server.add_manager(manager);
    auto cert = server.add_interface(manager + "/1",
                                     "xyz.openbmc_project.Certs.Certificate");
    cert->register_property("CertificateString", std::string("PEM"));
    cert->initialize();

    runFor(std::chrono::milliseconds(500));

    EXPECT_TRUE(hasAssociation(*integrity, "responder_identitified_by",
                               manager + "/1"));
}

// Without inventory or system paths only the certificate links are kept, and
// an unchanged system path or certificate set leaves the links alone.
TEST_F(TpmIntegrityTest, LinksSkipEmptyPathsAndUnchangedInputs)
{
    TpmIntegrity bare(*conn, "TPM_E", "", "", dir);
    EXPECT_TRUE(bare.associations().empty());
    bare.applyCertificates({});
    EXPECT_TRUE(bare.associations().empty());

    auto integrity = make();
    const auto before = integrity->associations();
    integrity->update(systemPath, "2.0");
    EXPECT_EQ(integrity->typeVersion(), "2.0");
    EXPECT_EQ(integrity->associations(), before);
}

// A certificate read that completes after the object is gone is ignored.
TEST_F(TpmIntegrityTest, LateCertificateReplyIgnored)
{
    auto integrity = make();
    integrity->refreshCertificates("xyz.openbmc_project.Test.NoSuchService");
    integrity.reset();
    runFor(std::chrono::milliseconds(500));
    SUCCEED();
}

// Stored sets with missing keys or wrong value types are ignored.
TEST_F(TpmIntegrityTest, MalformedStoreIgnored)
{
    std::filesystem::create_directories(dir);
    for (const char* doc :
         {R"({"Measurements": []})", R"({"LastUpdated": 1})",
          R"({"LastUpdated": 1, "Measurements": [{"Pcr": 0}]})",
          R"({"LastUpdated": 1, "Measurements": [{"Pcr": 0,
              "HashAlgorithm": "SHA256", "Digest": "00"}]})"})
    {
        {
            auto integrity = make();
            std::ofstream(integrity->storeFile()) << doc;
        }
        auto restored = make();
        EXPECT_TRUE(restored->measurements().empty()) << doc;
    }
}
