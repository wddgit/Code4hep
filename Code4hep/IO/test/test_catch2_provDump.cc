#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "catch2/catch_all.hpp"
#include "podio/FrameCategories.h"
#include "podio/Writer.h"

#include "FWCore/ParameterSet/interface/ParameterSet.h"
#include "FWCore/ParameterSet/interface/Registry.h"
#include "FWCore/Utilities/interface/Digest.h"
#include "FWCore/Utilities/interface/FriendlyName.h"

#include "Code4hep/IO/ProvDump.h"
#include "Code4hep/IO/ParameterSetMetadata.h"
#include "ParameterSetMetadataTestHelpers.h"
#include "Code4hep/IO/ProcessHistoryMetadata.h"
#include "Code4hep/IO/ProductDescriptionMetadata.h"
#include "Code4hep/IO/ParentageMetadata.h"

namespace {
  constexpr auto tag = "[ProvDump]";

  struct Result {
    int status;
    std::string out;
    std::string err;
  };

  Result run(std::vector<std::string> const& args) {
    std::vector<char const*> argv{"c4hProvDump"};
    for (auto const& arg : args)
      argv.push_back(arg.c_str());
    std::ostringstream out, err;
    int const status = c4h::provDump(static_cast<int>(argv.size()), argv.data(), out, err);
    return {status, out.str(), err.str()};
  }

  struct File {
    std::string name = "provDumpMetadata.root";
    ~File() { std::filesystem::remove(name); }

    void write(podio::Frame const& metadata, int count = 1, edm::ProcessHistory const* history = nullptr) const {
      auto writer = podio::makeWriter(name, "ROOT");
      for (int i = 0; i != count; ++i)
        writer.writeFrame(metadata, podio::Category::Metadata);
      if (count == 1) {
        auto dictionary = c4h::ParentageDictionary::restore(metadata);
        if (dictionary) {
          podio::Frame event;
          if (history)
            event.putParameter(c4h::eventProcessHistoryKey, c4h::historyIDString(history->id()));
          c4h::saveEventParentage(event, c4h::EventParentage{}, *dictionary);
          writer.writeEvent(event);
        }
      }
      if (count == 0) {
        podio::Frame event;
        event.putParameter("ordinary", 1);
        writer.writeFrame(event, podio::Category::Event);
      }
      writer.finish();
    }
  };

  void addProduct(podio::Frame& metadata, std::string const& label = "producer") {
    c4h::ParentageDictionary{}.save(metadata);
    // Deliberately use a class without a converter: inspection needs no plugin.
    std::string const type = "example::StoredCollection";
    auto const friendly = edm::friendlyname::friendlyName(type);
    edm::BranchID const id(friendly + "_" + label + "_items_SIM.");
    auto const text = std::to_string(id.id());
    auto const key = c4h::productDescriptionPrefix + text;
    metadata.putParameter(c4h::productDescriptionVersionKey, 1);
    auto ids = metadata.getParameter<std::vector<std::string>>(c4h::productDescriptionIDsKey)
                   .value_or(std::vector<std::string>{});
    ids.push_back(text);
    metadata.putParameter(c4h::productDescriptionIDsKey, ids);
    metadata.putParameter(key, std::vector<std::string>{"0", label, "SIM", "items", type, friendly, "0",
                                                       label + "items"});
    metadata.putParameter(key + ".aliases", std::vector<std::string>{"publicItems"});
  }
}

TEST_CASE("Provenance dump validates command line before opening files", tag) {
  auto help = run({"--help"});
  REQUIRE(help.status == 0);
  REQUIRE(help.out.find("--dumpPSetID") != std::string::npos);
  REQUIRE(help.out.find("--showAllModules") != std::string::npos);
  REQUIRE(help.out.find("--findMatch") != std::string::npos);
  REQUIRE(help.out.find("--event") != std::string::npos);
  REQUIRE(help.err.empty());
  auto missingFile = run({});
  REQUIRE(missingFile.status == 2);
  REQUIRE(missingFile.out.find("Data file not specified") != std::string::npos);
  REQUIRE(run({"--unknown"}).status == 1);
  REQUIRE(run({"one.root", "two.root"}).status == 1);
  REQUIRE(run({"missing.root", "-d", "--event=-1"}).err.find("nonnegative integer") != std::string::npos);
  REQUIRE(run({"missing.root", "--event", "0"}).err.find("requires -d, -x, or -c") != std::string::npos);
  for (auto const& id : {std::string(16, 'a'), std::string(31, 'a'), std::string(32, 'g'), std::string(32, 'A')}) {
    auto result = run({"missing.root", "-i", id});
    REQUIRE(result.status == 1);
    REQUIRE(result.err.find("32 lowercase hexadecimal") != std::string::npos);
  }
}

TEST_CASE("Plain podio and metadata cardinality are handled explicitly", tag) {
  File file;
  podio::Frame metadata;
  metadata.putParameter("ordinary", "metadata");
  SECTION("No metadata category") { file.write(metadata, 0); }
  SECTION("Unrelated metadata") { file.write(metadata); }
  SECTION("Multiple metadata frames") {
    file.write(metadata, 2);
    auto result = run({file.name});
    REQUIRE(result.status == 1);
    REQUIRE(result.err.find("Expected one") != std::string::npos);
    return;
  }
  auto result = run({file.name});
  REQUIRE(result.status == 0);
  REQUIRE(result.out.find("no persisted Code4hep") != std::string::npos);
  auto missing = run({file.name, "-i", std::string(32, '1')});
  REQUIRE(missing.status == 1);
  REQUIRE(missing.err.find("not available") != std::string::npos);
}

TEST_CASE("Synthetic provenance prints stored identities and ordered recursive configurations", tag) {
  edm::ParameterSet nested;
  nested.addParameter<int>("nestedValue", 731);
  edm::ParameterSet module;
  module.addParameter<std::string>("@module_type", "ExampleProducer");
  module.addParameter<edm::ParameterSet>("nested", nested);
  edm::ParameterSet es;
  es.addParameter<int>("esValue", 19);
  edm::ParameterSet extra;
  extra.addParameter<int>("extraValue", 23);
  edm::ParameterSet process;
  process.addParameter<edm::ParameterSet>("producer", module);
  process.addParameter<edm::ParameterSet>("esProducer", es);
  process.addParameter<edm::ParameterSet>("unused", extra);
  process.addParameter<edm::ParameterSet>("settings", extra);
  process.addParameter<edm::ParameterSet>("@main_input", extra);
  process.addParameter<edm::ParameterSet>("@trigger_paths", extra);
  process.addParameter<edm::ParameterSet>("@internal", extra);
  process.addParameter<std::vector<edm::ParameterSet>>("userVector", {extra});
  process.addParameter<std::vector<edm::ParameterSet>>("@internalVector", {extra});
  for (auto const& name : {"inputComponent", "looperComponent", "preferComponent", "aliasComponent"})
    process.addParameter<edm::ParameterSet>(name, extra);
  process.addParameter<std::vector<std::string>>("@all_sources", {"inputComponent"});
  process.addParameter<std::vector<std::string>>("@all_loopers", {"looperComponent"});
  process.addParameter<std::vector<std::string>>("@all_esprefers", {"preferComponent"});
  process.addParameter<std::vector<std::string>>("@all_aliases", {"aliasComponent"});
  process.addParameter<std::vector<std::string>>("@all_modules", {"producer", "unused"});
  process.addParameter<std::vector<std::string>>("@all_esmodules", {"esProducer"});
  process.addParameter<std::vector<std::string>>("@all_essources", {});
  process.registerIt();
  auto metadata = c4h::saveParameterSets();
  addProduct(metadata);
  addProduct(metadata, "source");
  addProduct(metadata, "TriggerResults");
  edm::HardwareResourcesDescription hardware;
  hardware.microarchitecture = "test-architecture";
  hardware.cpuModels = {"test CPU A", "test CPU B"};
  hardware.selectedAccelerators = {"cpu"};
  edm::ProcessHistory history;
  history.emplace_back("SIM", process.id(), "release-first", hardware);
  history.emplace_back("NEXT", process.id(), "release-second", edm::HardwareResourcesDescription{});
  c4h::saveProcessHistories(metadata, {{history.id(), history}});
  File file;
  file.write(metadata, 1, &history);
  auto result = run({file.name, "--showHistoryID"});
  REQUIRE(result.status == 0);
  REQUIRE(result.err.empty());
  REQUIRE(result.out.find("produceritems") != std::string::npos);
  REQUIRE(result.out.find("publicItems") != std::string::npos);
  REQUIRE(result.out.find(" BranchID ") != std::string::npos);
  REQUIRE(result.out.find("Configuration id:") != std::string::npos);
  REQUIRE(result.out.find("release-first") < result.out.find("release-second"));
  REQUIRE(result.out.find("test-architecture") != std::string::npos);
  // Every hardware line is indented under its process.
  REQUIRE(result.out.find("\n  microarchitecture: test-architecture\n"
                          "  accelerators: cpu\n"
                          "  CPU models: test CPU A, test CPU B\n") != std::string::npos);
  REQUIRE(result.out.find("nestedValue") != std::string::npos);
  REQUIRE(result.out.find("ESModule: esProducer SIM") != std::string::npos);
  REQUIRE(result.out.find("Module: unused ") == std::string::npos);
  REQUIRE(result.out.find("Module: source SIM") != std::string::npos);
  REQUIRE(result.out.find("Module: TriggerResults SIM") != std::string::npos);
  auto dependencies = run({file.name, "-d"});
  REQUIRE(dependencies.status == 0);
  REQUIRE(dependencies.out.find("unknown boundary: no provenance record") != std::string::npos);

  auto all = run({file.name, "-p", "-a", "-e", "-t", "-s"});
  REQUIRE(all.status == 0);
  REQUIRE(all.out.find(" products: {") == std::string::npos);
  REQUIRE(all.out.find("Module: producer SIM") != std::string::npos);
  REQUIRE(all.out.find("Module: unused SIM") != std::string::npos);
  REQUIRE(all.out.find("ESModule: esProducer ") == std::string::npos);
  REQUIRE(all.out.find("PSet: settings SIM") != std::string::npos);
  REQUIRE(all.out.find("VPSet: userVector SIM") != std::string::npos);
  REQUIRE(all.out.find("PSet: @") == std::string::npos);
  REQUIRE(all.out.find("VPSet: @") == std::string::npos);
  for (auto const& name : {"inputComponent", "looperComponent", "preferComponent", "aliasComponent"})
    REQUIRE(all.out.find(std::string("PSet: ") + name) == std::string::npos);

  auto filtered = run({file.name, "-f", "producer", "-f", "SIM", "-e"});
  REQUIRE(filtered.status == 0);
  REQUIRE(filtered.out.find("produceritems") != std::string::npos);
  REQUIRE(filtered.out.find("nestedValue") != std::string::npos);
  REQUIRE(filtered.out.find("esValue") == std::string::npos);
  REQUIRE(filtered.out.find("Module: source ") == std::string::npos);
  REQUIRE(filtered.out.find("Module: TriggerResults ") == std::string::npos);
  auto noMatch = run({file.name, "-f", "produceritems", "-f", "publicItemsTypo", "-e"});
  REQUIRE(noMatch.status == 0);
  REQUIRE(noMatch.out.find(" products: {") == std::string::npos);
  REQUIRE(noMatch.out.find("Module: producer ") == std::string::npos);
  std::ostringstream id;
  id << process.id();
  auto dump = run({file.name, "-i", id.str()});
  REQUIRE(dump.status == 0);
  REQUIRE(dump.out.find("nestedValue") != std::string::npos);
  REQUIRE(dump.out.find("Processing histories") == std::string::npos);
}

TEST_CASE("Products survive absent process PSets and missing nested PSets are diagnostic", tag) {
  File file;
  podio::Frame metadata;
  SECTION("Absent process PSet") {
    addProduct(metadata);
    edm::ProcessHistory history;
    history.emplace_back("SIM", edm::ParameterSetID(std::string(32, '3')), "test-release", edm::HardwareResourcesDescription{});
    c4h::saveProcessHistories(metadata, {{history.id(), history}});
    file.write(metadata);
    auto result = run({file.name});
    REQUIRE(result.status == 1);
    REQUIRE(result.out.find("produceritems") != std::string::npos);
    REQUIRE(result.err.find("Missing process ParameterSet") != std::string::npos);
  }
  SECTION("Nested references stay file scoped and do not hide available siblings") {
    edm::ParameterSet outside;
    outside.addParameter<int>("valueOnlyInRegistry", 371);
    outside.registerIt();
    std::string outsideID;
    outside.id().toString(outsideID);
    std::string const availableBlob = "<availableSibling=+I(+42)>";
    auto const availableID = cms::Digest(availableBlob).digest();
    std::string const blob = "<child=+Q(" + outsideID + ");children=+q{" + outsideID + "," +
                             availableID.toString() + "}>";
    cms::Digest digest(blob);
    auto const id = digest.digest();
    metadata = c4h::test::metadataFrame({id.compactForm(), availableID.compactForm()}, {blob, availableBlob});
    file.write(metadata);
    std::ostringstream text;
    text << id;
    auto result = run({file.name, "-i", text.str()});
    REQUIRE(result.status == 1);
    auto const diagnostic = "<ParameterSet " + outsideID + " unavailable in this file>";
    REQUIRE(result.out.find("child: PSet tracked = (" + diagnostic) != std::string::npos);
    auto const vector = result.out.find("children: VPSet tracked");
    REQUIRE(vector != std::string::npos);
    REQUIRE(result.out.find(diagnostic, vector) != std::string::npos);
    REQUIRE(result.out.find("availableSibling:", vector) != std::string::npos);
    REQUIRE(result.out.find("valueOnlyInRegistry") == std::string::npos);
  }
}

TEST_CASE("Modules of a non-Code4hep process are listed once with one explanation", tag) {
  // PodioSource gives products from a file without Code4hep metadata a process whose
  // ParameterSet is empty; writing them again stores that history and ParameterSet.
  edm::ParameterSet empty;
  empty.registerIt();
  auto metadata = c4h::saveParameterSets();
  addProduct(metadata);
  addProduct(metadata, "other");
  edm::ProcessHistory history;
  history.emplace_back("SIM", empty.id(), "", edm::HardwareResourcesDescription{});
  c4h::saveProcessHistories(metadata, {{history.id(), history}});
  File file;
  file.write(metadata);
  auto const result = run({file.name, "-p", "-s"});
  REQUIRE(result.status == 0);
  REQUIRE(result.err.empty());
  REQUIRE(result.out.find("\n\n    Process SIM is not a Code4hep process, so no module configurations are available.\n"
                          "    Modules (podio collection names) with products from this process:\n\n"
                          "      other\n"
                          "      producer\n\n") != std::string::npos);
  REQUIRE(result.out.find("Module: producer ") == std::string::npos);
  REQUIRE(result.out.find("Exception") == std::string::npos);
  REQUIRE(result.out.find("unavailable") == std::string::npos);

  // The filter selects labels; with no match the explanation is omitted.
  auto const filtered = run({file.name, "-p", "-f", "other"});
  REQUIRE(filtered.out.find("      other\n") != std::string::npos);
  REQUIRE(filtered.out.find("      producer\n") == std::string::npos);
  auto const none = run({file.name, "-p", "-f", "nomatch"});
  REQUIRE(none.out.find("is not a Code4hep process") == std::string::npos);
}

TEST_CASE("PSet dump uses packed binary IDs and file membership", tag) {
  File file;
  // The ID must be the blob's digest; its compact form is arbitrary binary bytes.
  std::string const blob = "<binaryDumpValue=+I(+42)>";
  cms::Digest digest(blob);
  edm::ParameterSetID const id(digest.digest().toString());
  auto const metadata = c4h::test::metadataFrame({id.compactForm()}, {blob});
  file.write(metadata);
  std::string text;
  id.toString(text);
  auto const result = run({file.name, "-i", text});
  REQUIRE(result.status == 0);
  REQUIRE(result.out.find("binaryDumpValue") != std::string::npos);

  edm::ParameterSet other;
  other.addParameter<int>("parameterSetMetadataNotInDumpFile", 987654);
  other.registerIt();
  text.clear();
  other.id().toString(text);
  REQUIRE(edm::pset::Registry::instance()->getMapped(other.id()) != nullptr);
  auto const missing = run({file.name, "-i", text});
  REQUIRE(missing.status == 1);
  REQUIRE(missing.err.find("not available in this file") != std::string::npos);
}

TEST_CASE("PSet dump bounds nesting depth, not indentation", tag) {
  // The root is at depth zero, and entries at depth 64 are not expanded.
  auto const depth = GENERATE(63, 64);
  edm::ParameterSet pset;
  pset.addParameter<int>("innermostNestingValue", depth);
  for (int level = 0; level != depth; ++level) {
    edm::ParameterSet parent;
    parent.addParameter<edm::ParameterSet>("child", pset);
    pset = parent;
  }
  pset.registerIt();
  File file;
  file.write(c4h::saveParameterSets());
  std::string text;
  pset.id().toString(text);
  auto const result = run({file.name, "-i", text});
  if (depth == 63) {
    REQUIRE(result.status == 0);
    REQUIRE(result.out.find("innermostNestingValue") != std::string::npos);
  } else {
    REQUIRE(result.status == 1);
    REQUIRE(result.out.find("nesting limit reached") != std::string::npos);
    REQUIRE(result.out.find("innermostNestingValue") == std::string::npos);
  }
}

TEST_CASE("Dependency dump is event scoped and distinguishes absent records from no recorded parents", tag) {
  File file;
  podio::Frame metadata;
  addProduct(metadata);
  auto products = *c4h::restoreStoredProductDescriptions(metadata);
  auto root = products.begin()->first;
  edm::BranchID const ancestor(123), boundary(456);
  edm::Parentage rootParents(std::vector<edm::BranchID>{ancestor, boundary});
  c4h::ParentageDictionary dictionary;
  dictionary.insert(rootParents.id(), rootParents);
  dictionary.save(metadata);
  c4h::EventParentage first, second, absent;
  first.records = {edm::ProductProvenance(root, rootParents.id()), edm::ProductProvenance(ancestor, edm::Parentage{}.id())};
  second.records = {edm::ProductProvenance(root)};
  {
    auto writer = podio::makeWriter(file.name, "ROOT");
    writer.writeFrame(metadata, podio::Category::Metadata);
    for (auto const& snapshot : {first, second, absent}) {
      podio::Frame event;
      c4h::saveEventParentage(event, snapshot, dictionary);
      writer.writeEvent(event);
    }
    // Keep the parameter layout while making only this event's schema invalid.
    // File-only and event-0 reads must not scan it.
    podio::Frame malformed;
    c4h::saveEventParentage(malformed, absent, dictionary);
    malformed.putParameter(c4h::eventParentageVersionKey, 2);
    writer.writeEvent(malformed);
    writer.finish();
  }
  auto immediate = run({file.name, "-d"});
  REQUIRE(immediate.status == 0);
  REQUIRE(immediate.out.find("event index 0") != std::string::npos);
  REQUIRE(immediate.out.find(c4h::noRecordedParents) != std::string::npos);
  REQUIRE(immediate.out.find("unknown boundary: no provenance record") != std::string::npos);
  auto extended = run({file.name, "-x", "-c"});
  REQUIRE(extended.status == 0);
  REQUIRE(extended.out.find("Ancestors:") != std::string::npos);
  REQUIRE(extended.out.find("Descendants") != std::string::npos);
  auto noParents = run({file.name, "-d", "--event", "1"});
  REQUIRE(noParents.status == 0);
  REQUIRE(noParents.out.find(c4h::noRecordedParents) != std::string::npos);
  REQUIRE(noParents.out.find("BranchID 123") == std::string::npos);
  REQUIRE(noParents.out.find(" dependencies: {\n }\n Product parentage status: {") != std::string::npos);
  auto noRecord = run({file.name, "-d", "--event", "2"});
  REQUIRE(noRecord.status == 0);
  REQUIRE(noRecord.out.find("unknown boundary: no provenance record") != std::string::npos);
  REQUIRE(noRecord.out.find(c4h::noRecordedParents) == std::string::npos);
  REQUIRE(run({file.name}).status == 0);
  auto malformed = run({file.name, "-d", "--event", "3"});
  REQUIRE(malformed.status == 1);
  REQUIRE(malformed.err.find("Could not read parentage for event index 3") != std::string::npos);
  auto outOfRange = run({file.name, "-d", "--event", "4"});
  REQUIRE(outOfRange.status == 1);
  REQUIRE(outOfRange.err.find("Event index 4 is out of range") != std::string::npos);
}

TEST_CASE("Event parentage is printed only under the selected process configuration", tag) {
  edm::ParameterSet firstModule, secondModule;
  firstModule.addParameter<int>("firstConfiguration", 1);
  secondModule.addParameter<int>("secondConfiguration", 2);
  edm::ParameterSet firstProcess, secondProcess;
  firstProcess.addParameter<edm::ParameterSet>("producer", firstModule);
  secondProcess.addParameter<edm::ParameterSet>("producer", secondModule);
  firstProcess.registerIt();
  secondProcess.registerIt();

  auto metadata = c4h::saveParameterSets();
  addProduct(metadata);
  edm::ProcessHistory first, second;
  first.emplace_back("SIM", firstProcess.id(), "first-release", edm::HardwareResourcesDescription{});
  second.emplace_back("SIM", secondProcess.id(), "second-release", edm::HardwareResourcesDescription{});
  c4h::saveProcessHistories(metadata, {{first.id(), first}, {second.id(), second}});

  File file;
  file.write(metadata, 1, &second);
  auto const result = run({file.name, "-d", "-x", "-c", "-p"});
  REQUIRE(result.status == 0);
  REQUIRE(result.err.empty());
  auto const inactive = result.out.find("firstConfiguration:");
  auto const active = result.out.find("secondConfiguration:");
  REQUIRE(inactive != std::string::npos);
  REQUIRE(active != std::string::npos);
  for (auto const* heading : {" dependencies: {", " Ancestors: {", " Descendants: {", " Product parentage status: {"}) {
    auto const position = result.out.find(heading);
    REQUIRE(position != std::string::npos);
    REQUIRE(position > active);
    REQUIRE((inactive < active || position < inactive));
    REQUIRE(result.out.find(heading, position + 1) == std::string::npos);
  }
}

TEST_CASE("Code4hep product metadata requires the parentage schema", tag) {
  File file;
  podio::Frame metadata;
  metadata.putParameter(c4h::productDescriptionVersionKey, 1);
  metadata.putParameter(c4h::productDescriptionIDsKey, std::vector<std::string>{});
  file.write(metadata);
  auto result = run({file.name});
  REQUIRE(result.status == 1);
  REQUIRE(result.err.find("Missing Code4hep parentage dictionary") != std::string::npos);
}
