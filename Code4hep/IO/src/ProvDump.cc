#include "Code4hep/IO/ProvDump.h"

#include "Code4hep/IO/ParameterSetMetadata.h"
#include "Code4hep/IO/ParentageMetadata.h"
#include "Code4hep/IO/ProcessHistoryMetadata.h"
#include "Code4hep/IO/ProductDescriptionMetadata.h"
#include "DataFormats/Provenance/interface/ParameterSetID.h"
#include "DataFormats/Provenance/interface/ProcessHistoryRegistry.h"
#include "FWCore/ParameterSet/interface/ParameterSet.h"
#include "FWCore/ParameterSet/interface/Registry.h"

#include "FWCore/Utilities/interface/Algorithms.h"
#include "FWCore/Utilities/interface/Exception.h"

#include "podio/FrameCategories.h"
#include "podio/Reader.h"

#include "boost/program_options.hpp"

#include <format>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <exception>
#include <iterator>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

static std::string const triggerResults = std::string("TriggerResults");
static std::string const triggerPaths = std::string("@trigger_paths");
static std::string const source = std::string("source");
static std::string const input = std::string("@main_input");

namespace {
  class PSetPrinter {
  public:
    PSetPrinter(std::set<edm::ParameterSetID> const& ids, int& errors) : ids_(ids), errors_(errors) {}

    edm::ParameterSet const* find(edm::ParameterSetID const& id) const {
      return ids_.count(id) ? edm::pset::Registry::instance()->getMapped(id) : nullptr;
    }

    void print(std::ostream& os, edm::ParameterSet const& pset, std::string const& indent, unsigned depth = 0) const;
    void print(std::ostream& os, edm::VParameterSetEntry const& entry, std::string const& indent, unsigned depth = 0) const;
    void printReference(std::ostream& os, edm::ParameterSetID const& id, std::string const& indent, unsigned depth) const;

  private:
    std::set<edm::ParameterSetID> const& ids_;
    int& errors_;
  };

  struct ModuleInformation {
    std::set<unsigned int> processSimpleIDs;
    std::map<std::pair<std::string, edm::BranchID>, c4h::StoredProductDescription const*> products;
  };
  // key is ParameterSetID string representation
  using IdToBranches = std::map<std::string, ModuleInformation>;
  // key is data product's (process name, module label)
  using ModuleToIdBranches = std::map<std::pair<std::string, std::string>, IdToBranches>;

  std::string branchName(c4h::StoredProductDescription const& product) {
    auto const& fields = product.fields;
    return fields[c4h::kFriendlyClassName] + '_' + fields[c4h::kModuleLabel] + '_' + fields[c4h::kInstance] + '_' +
           fields[c4h::kProcessName] + '.';
  }

  using BranchIDs = std::set<edm::BranchID>;
  using BranchLinks = std::map<edm::BranchID, BranchIDs>;

  BranchIDs reachableBranches(BranchLinks const& links, BranchIDs const& roots) {
    BranchIDs visited = roots;
    BranchIDs reachable;
    std::vector<edm::BranchID> pending(roots.begin(), roots.end());
    while (!pending.empty()) {
      auto const current = pending.back();
      pending.pop_back();
      auto const next = links.find(current);
      if (next != links.end()) {
        for (auto const& id : next->second) {
          reachable.insert(id);
          if (visited.insert(id).second) {
            pending.push_back(id);
          }
        }
      }
    }
    return reachable;
  }

  edm::BranchID originalBranchID(edm::BranchID id, c4h::StoredProductDescription const& product) {
    // Stored product metadata already validated the alias target as a BranchID.
    auto const& target = product.fields[c4h::kAliasFor];
    return target == "0" ? id : edm::BranchID(static_cast<edm::BranchID::value_type>(std::stoul(target)));
  }

  std::vector<std::string> componentNames(edm::ParameterSet const& process, std::string const& key) {
    if (process.existsAs<std::vector<std::string>>(key)) {
      return process.getParameter<std::vector<std::string>>(key);
    }
    return {};
  }

  class HistoryNode {
  public:
    HistoryNode() = default;

    HistoryNode(edm::ProcessConfiguration const& iConfig, unsigned int iSimpleId)
        : config_(iConfig), simpleId_(iSimpleId) {}

    edm::ParameterSetID const& parameterSetID() const { return config_.parameterSetID(); }

    std::string const& processName() const { return config_.processName(); }

    void print(std::ostream& os) const { os << config_.processName() << " [" << simpleId_ << "]"; }

    edm::ProcessConfigurationID configurationID() const { return config_.id(); }

  private:
    edm::ProcessConfiguration config_;
    unsigned int simpleId_ = 0;
  };

  class HistoryChain {
  public:
    explicit HistoryChain(edm::ProcessHistoryID id) : historyId_(id) {}

    void addChild(HistoryNode const& child) { children_.push_back(child); }

    void reserve(std::size_t s) { children_.reserve(s); }

    std::size_t size() const { return children_.size(); }

    typedef std::vector<HistoryNode>::const_iterator const_iterator;
    typedef std::vector<HistoryNode>::iterator iterator;

    iterator begin() { return children_.begin(); }
    iterator end() { return children_.end(); }

    const_iterator begin() const { return children_.begin(); }
    const_iterator end() const { return children_.end(); }

    void printHistory(std::ostream& out, bool showHistoryID) const;

  private:
    std::vector<HistoryNode> children_;
    edm::ProcessHistoryID historyId_;
  };

  std::ostream& operator<<(std::ostream& os, HistoryNode const& node) {
    node.print(os);
    return os;
  }

  std::string formatHeader(std::string_view text) {
    constexpr std::string_view decoration = "---------";
    return std::format("{}{}{}", decoration, text, decoration);
  }
}  // namespace

void HistoryChain::printHistory(std::ostream& out, bool showHistoryID) const {
  constexpr std::string_view indent = "  ";
  out << "History: {" << std::endl;
  if (showHistoryID) {
    out << indent << "History id: " << historyId_ << std::endl;
  }
  for (auto const& item : children_) {
    out << indent << item << std::endl;
    if (showHistoryID) {
      out << indent << indent << "Configuration id: " << item.configurationID() << std::endl;
    }
  }
  out << "}" << std::endl;
}

std::string eventSetupComponent(char const* iType,
                                std::string const& iCompName,
                                edm::ParameterSet const& iProcessConfig,
                                std::string const& iProcessName,
                                PSetPrinter const& printer) {
  std::ostringstream result;
  auto const entry = iProcessConfig.psetTable().find(iCompName);
  auto const* pset = entry == iProcessConfig.psetTable().end() ? nullptr : printer.find(entry->second.id());
  auto name = pset && pset->existsAs<std::string>("@module_label")
                  ? pset->getParameter<std::string>("@module_label")
                  : iCompName;
  if (name.empty() && pset && pset->existsAs<std::string>("@module_type")) {
    name = pset->getParameter<std::string>("@module_type");
  }

  result << iType << ": " << name << " " << iProcessName << "\n"
         << " parameters: ";
  if (pset) {
    printer.print(result, *pset, " ");
  } else if (entry != iProcessConfig.psetTable().end()) {
    printer.printReference(result, entry->second.id(), " ", 0);
  } else {
    result << "<unavailable>";
  }
  return result.str();
}

std::string nonProducerComponent(std::string const& iCompName,
                                 edm::ParameterSet const& iProcessConfig,
                                 std::string const& iProcessName,
                                 PSetPrinter const& printer) {
  return eventSetupComponent("Module", iCompName, iProcessConfig, iProcessName, printer);
}

static void appendToSet(std::set<std::string>& iSet, std::vector<std::string> const& iFrom) {
  for (auto const& n : iFrom) {
    iSet.insert(n);
  }
}

void PSetPrinter::printReference(std::ostream& os, edm::ParameterSetID const& id, std::string const& indent,
                                 unsigned depth) const {
  if (auto const* pset = find(id)) {
    print(os, *pset, indent, depth);
  } else {
    ++errors_;
    os << "<ParameterSet " << id << " unavailable in this file>";
  }
}

void PSetPrinter::print(std::ostream& os, edm::VParameterSetEntry const& entry, std::string const& indent,
                        unsigned depth) const {
  // The public API provides the stored IDs as +q{id,id,...}; vpset() resolves them globally.
  auto const encoded = entry.toString();
  auto ids = std::string_view(encoded).substr(3, encoded.size() - 4);
  os << "VPSet " << (entry.isTracked() ? "tracked" : "untracked") << " = ({\n";
  while (!ids.empty()) {
    auto const comma = ids.find(',');
    os << indent << ' ';
    printReference(os, edm::ParameterSetID(std::string(ids.substr(0, comma))), indent + ' ', depth + 1);
    if (comma == std::string_view::npos) {
      os << '\n';
      break;
    }
    os << ",\n";
    ids.remove_prefix(comma + 1);
  }
  os << indent << "})";
}

void PSetPrinter::print(std::ostream& os, edm::ParameterSet const& pset, std::string const& indent,
                        unsigned depth) const {
  if (depth >= 64) {
    ++errors_;
    os << "<ParameterSet unavailable: nesting limit reached>";
    return;
  }
  auto const childIndent = indent + ' ';
  os << "{\n";
  for (auto const& [name, entry] : pset.tbl()) {
    os << childIndent << name << ": " << entry << '\n';
  }
  for (auto const& [name, entry] : pset.psetTable()) {
    os << childIndent << name << ": PSet " << (entry.isTracked() ? "tracked" : "untracked") << " = (";
    printReference(os, entry.id(), childIndent, depth + 1);
    os << ")\n";
  }
  for (auto const& [name, entry] : pset.vpsetTable()) {
    os << childIndent << name << ": ";
    print(os, entry, childIndent, depth);
    os << '\n';
  }
  os << indent << '}';
}

class ProvenanceDumper {
public:
  ProvenanceDumper(std::string const& filename,
                   bool showDependencies,
                   bool extendedAncestors,
                   bool extendedDescendants,
                   std::size_t eventIndex,
                   bool excludeESModules,
                   bool showAllModules,
                   bool showTopLevelPSets,
                   bool showHistoryID,
                   std::vector<std::string> const& findMatch,
                   bool dontPrintProducts,
                   std::optional<edm::ParameterSetID> dumpPSetID,
                   bool sort,
                   std::ostream& out,
                   std::ostream& err);

  ProvenanceDumper(ProvenanceDumper const&) = delete;             // Disallow copying and moving
  ProvenanceDumper& operator=(ProvenanceDumper const&) = delete;  // Disallow copying and moving

  // Write the provenenace information to the given stream.
  void dump();
  void printErrors(std::ostream& os);
  int exitCode() const;

private:
  std::string filename_;
  int exitCode_;
  std::stringstream errorLog_;
  int errorCount_;
  edm::ProcessConfigurationVector phc_;
  edm::ProcessHistoryVector phv_;
  std::set<edm::ParameterSetID> fileParameterSets_;
  std::vector<HistoryChain> histories_;
  bool showDependencies_;
  bool extendedAncestors_;
  bool extendedDescendants_;
  std::size_t eventIndex_;
  bool excludeESModules_;
  bool showOtherModules_;
  bool showTopLevelPSets_;
  bool showHistoryID_;
  std::vector<std::string> findMatch_;
  bool dontPrintProducts_;
  std::optional<edm::ParameterSetID> dumpPSetID_;
  bool const sort_;
  std::ostream& out_;
  std::ostream& err_;

  // The "simple ID" unsigned int is a counter for processes that have
  // the same name but with different ProcessConfigurationID. The
  // "simple ID" is used in the process history and configuration
  // printouts for human-friendlier identification of processes than
  // the ProcessConfigurationID.
  using ProcessSimpleIDsType = std::map<edm::ProcessConfigurationID, unsigned int>;

  void work_();
  ProcessSimpleIDsType dumpProcessHistory_();
  void dumpOtherModulesHistory_(ModuleToIdBranches const&);
  void dumpEventSetupHistory_();
  void dumpTopLevelPSetsHistory_();

  bool matchToFindMatch_(std::string_view str) const {
    if (findMatch_.empty())
      return true;
    for (auto const& stringToFind : findMatch_) {
      if (str.find(stringToFind) == std::string::npos) {
        return false;
      }
    }
    return true;
  }

  void dumpParameterSetForID_(edm::ParameterSetID const& id);
  edm::ParameterSet const* findFileParameterSet_(edm::ParameterSetID const& id) const;
};

ProvenanceDumper::ProvenanceDumper(std::string const& filename,
                                   bool showDependencies,
                                   bool extendedAncestors,
                                   bool extendedDescendants,
                                   std::size_t eventIndex,
                                   bool excludeESModules,
                                   bool showOtherModules,
                                   bool showTopLevelPSets,
                                   bool showHistoryID,
                                   std::vector<std::string> const& findMatch,
                                   bool dontPrintProducts,
                                   std::optional<edm::ParameterSetID> dumpPSetID,
                                   bool sort,
                                   std::ostream& out,
                                   std::ostream& err)
    : filename_(filename),
      exitCode_(0),
      errorLog_(),
      errorCount_(0),
      showDependencies_(showDependencies),
      extendedAncestors_(extendedAncestors),
      extendedDescendants_(extendedDescendants),
      eventIndex_(eventIndex),
      excludeESModules_(excludeESModules),
      showOtherModules_(showOtherModules),
      showTopLevelPSets_(showTopLevelPSets),
      showHistoryID_(showHistoryID),
      findMatch_(findMatch),
      dontPrintProducts_(dontPrintProducts),
      dumpPSetID_(std::move(dumpPSetID)),
      sort_(sort),
      out_(out),
      err_(err) {}

void ProvenanceDumper::dump() { work_(); }

void ProvenanceDumper::printErrors(std::ostream& os) {
  if (!errorLog_.view().empty())
    os << errorLog_.str() << std::endl;
}

int ProvenanceDumper::exitCode() const { return exitCode_; }

edm::ParameterSet const* ProvenanceDumper::findFileParameterSet_(edm::ParameterSetID const& id) const {
  return fileParameterSets_.count(id) ? edm::pset::Registry::instance()->getMapped(id) : nullptr;
}

void ProvenanceDumper::dumpParameterSetForID_(edm::ParameterSetID const& id) {
  out_ << "ParameterSetID: " << id << '\n';
  if (auto const* pset = findFileParameterSet_(id)) {
    PSetPrinter(fileParameterSets_, errorCount_).print(out_, *pset, " ");
    out_ << '\n';
    if (errorCount_ != 0) {
      exitCode_ = 1;
    }
  } else {
    err_ << "ParameterSet " << id << " is not available in this file\n";
    exitCode_ = 1;
  }
  out_ << "     -------------------------\n";
}

ProvenanceDumper::ProcessSimpleIDsType ProvenanceDumper::dumpProcessHistory_() {
  out_ << formatHeader("Processing histories") << std::endl;

  ProcessSimpleIDsType simpleIDs;
  // expect the outer vector to not grow large so that linear search is still acceptable
  std::vector<std::vector<edm::ProcessConfiguration const*>> processesByName;
  histories_.reserve(phv_.size());
  for (auto const& ph : phv_) {
    // loop over the history entries to find ProcessConfigurations that are the same
    // use a simple count ID for each process that have the same name, but different ProcessConfigurationID
    histories_.emplace_back(ph.id());
    HistoryChain& chain = histories_.back();
    chain.reserve(ph.size());

    for (auto const& pc : ph) {
      unsigned int& id = simpleIDs[pc.id()];
      if (id == 0) {
        // first time seeing this ID
        auto found = std::ranges::find_if(processesByName, [&name = pc.processName()](auto const& pcs) {
          return pcs.front()->processName() == name;
        });
        if (found == processesByName.end()) {
          processesByName.emplace_back(std::initializer_list<edm::ProcessConfiguration const*>({&pc}));
          id = 1;
        } else {
          found->emplace_back(&pc);
          id = found->size();
        }
      }

      chain.addChild(HistoryNode(pc, id));
    }
    chain.printHistory(out_, showHistoryID_);
  }

  out_ << formatHeader("Processes") << std::endl;
  auto concatenate = [](std::ostream& os, std::vector<std::string> const& vs) {
    if (not vs.empty()) {
      os << vs.front();
      for (auto it = vs.begin() + 1; it != vs.end(); ++it) {
        os << ", " << *it;
      }
    }
  };
  constexpr std::string_view indent = "  ";
  for (auto const& processes : processesByName) {
    for (auto const* pc : processes) {
      if (pc->processName() == "PODIO" && pc->releaseVersion().empty()) {
        out_ << "Process PODIO is not a Code4hep process, so no information is available for that process.\n\n";
        continue;
      }
      auto const& hwresources = pc->hardwareResourcesDescription();
      out_ << "Process: " << pc->processName() << " [" << simpleIDs.at(pc->id()) << "]\n"
           << indent << "PSet id: " << pc->parameterSetID() << "\n"
           << indent << "version: '" << pc->releaseVersion() << "'\n"
           << indent << "microarchitecture: " << hwresources.microarchitecture << "\n"
           << indent << "accelerators: ";
      concatenate(out_, hwresources.selectedAccelerators);
      out_ << "\n" << indent << "CPU models: ";
      concatenate(out_, hwresources.cpuModels);
      if (not hwresources.gpuModels.empty()) {
        out_ << "\n" << indent << "GPU models: ";
        concatenate(out_, hwresources.gpuModels);
      }
      out_ << "\n" << std::endl;
    }
  }
  return simpleIDs;
}

void ProvenanceDumper::dumpOtherModulesHistory_(ModuleToIdBranches const& iModules) {
  for (auto const& chain : histories_) {
    for (auto const& node : chain) {
      auto const* pset = findFileParameterSet_(node.parameterSetID());
      if (!pset) {
        continue;
      }

      auto const& processConfig = *pset;
      std::vector<std::string> moduleStrings;
      //get all modules
      auto const modules = componentNames(processConfig, "@all_modules");
      for (auto& moduleLabel : modules) {
        //if we didn't already handle this from the branches
        if (iModules.end() == iModules.find(std::make_pair(node.processName(), moduleLabel))) {
          auto retValue = nonProducerComponent(moduleLabel, processConfig, node.processName(),
                                               PSetPrinter(fileParameterSets_, errorCount_));
          if (matchToFindMatch_(retValue)) {
            moduleStrings.push_back(std::move(retValue));
          }
        }
      }
      if (sort_) {
        std::sort(moduleStrings.begin(), moduleStrings.end());
      }
      std::copy(moduleStrings.begin(), moduleStrings.end(), std::ostream_iterator<std::string>(out_, "\n"));
    }
  }
}

void ProvenanceDumper::dumpEventSetupHistory_() {
  for (auto const& chain : histories_) {
    for (auto const& node : chain) {
      auto const* pset = findFileParameterSet_(node.parameterSetID());
      if (!pset) {
        continue;
      }

      auto const& processConfig = *pset;
      std::vector<std::string> sourceStrings, moduleStrings;

      //get the sources
      auto const sources = componentNames(processConfig, "@all_essources");
      for (auto const& sourceLabel : sources) {
        auto retValue = eventSetupComponent("ESSource", sourceLabel, processConfig, node.processName(),
                                           PSetPrinter(fileParameterSets_, errorCount_));
        if (matchToFindMatch_(retValue)) {
          sourceStrings.push_back(std::move(retValue));
        }
      }

      //get the modules
      auto const modules = componentNames(processConfig, "@all_esmodules");
      for (auto const& moduleLabel : modules) {
        auto retValue = eventSetupComponent("ESModule", moduleLabel, processConfig, node.processName(),
                                           PSetPrinter(fileParameterSets_, errorCount_));
        if (matchToFindMatch_(retValue)) {
          moduleStrings.push_back(std::move(retValue));
        }
      }

      if (sort_) {
        std::sort(sourceStrings.begin(), sourceStrings.end());
        std::sort(moduleStrings.begin(), moduleStrings.end());
      }

      std::copy(sourceStrings.begin(), sourceStrings.end(), std::ostream_iterator<std::string>(out_, "\n"));
      std::copy(moduleStrings.begin(), moduleStrings.end(), std::ostream_iterator<std::string>(out_, "\n"));
    }
  }
}

void ProvenanceDumper::dumpTopLevelPSetsHistory_() {
  for (auto const& chain : histories_) {
    for (auto const& node : chain) {
      auto const* pset = findFileParameterSet_(node.parameterSetID());
      if (!pset) {
        continue;
      }

      auto const& processConfig = *pset;
      //Need to get the names of PSets which are used by the framework (e.g. names of modules)
      std::set<std::string> namesToExclude;
      for (auto const* key : {"@all_modules", "@all_sources", "@all_loopers", "@all_esmodules", "@all_essources",
                              "@all_esprefers", "@all_aliases"}) {
        appendToSet(namesToExclude, componentNames(processConfig, key));
      }

      std::vector<std::string> results;
      auto const isUserParameter = [&](std::string const& name) {
        return !name.empty() && name.front() != '@' && !namesToExclude.count(name);
      };
      auto const addResult = [&](std::string retValue) {
        if (matchToFindMatch_(retValue)) {
          results.push_back(std::move(retValue));
        }
      };
      PSetPrinter const printer(fileParameterSets_, errorCount_);
      for (auto const& [name, entry] : processConfig.psetTable()) {
        if (entry.isTracked() && isUserParameter(name)) {
          std::ostringstream text;
          text << "PSet: " << name << " " << node.processName() << "\n parameters: ";
          printer.printReference(text, entry.id(), " ", 0);
          addResult(text.str());
        }
      }
      for (auto const& [name, entry] : processConfig.vpsetTable()) {
        if (entry.isTracked() && isUserParameter(name)) {
          std::ostringstream text;
          text << "VPSet: " << name << " " << node.processName() << "\n parameters: ";
          printer.print(text, entry, " ");
          addResult(text.str());
        }
      }
      if (sort_) {
        std::sort(results.begin(), results.end());
      }
      std::copy(results.begin(), results.end(), std::ostream_iterator<std::string>(out_, "\n"));
    }
  }
}

void ProvenanceDumper::work_() {
  bool const showEventParentage = showDependencies_ || extendedAncestors_ || extendedDescendants_;
  auto reader = podio::makeReader(filename_);
  auto const categories = reader.getAvailableCategories();
  std::optional<c4h::StoredProductDescriptions> products;
  std::optional<c4h::ParentageDictionary> dictionary;
  edm::ProcessHistoryRegistry histories;
  bool hasParameterSets = false;
  bool hasHistories = false;
  if (std::ranges::find(categories, podio::Category::Metadata) != categories.end()) {
    if (reader.getEntries(podio::Category::Metadata) != 1) {
      err_ << "Expected one file-level podio metadata frame in '" << filename_ << "'\n";
      exitCode_ = 1;
      return;
    }
    auto const metadata = reader.readFrame(podio::Category::Metadata, 0);
    hasParameterSets = metadata.getParameter<std::vector<int>>(c4h::parameterSetVersionKey).has_value();
    auto const ids = c4h::readParameterSetIDs(metadata);
    c4h::restoreParameterSets(metadata);
    fileParameterSets_.insert(ids.begin(), ids.end());

    if (!dumpPSetID_) {
      products = c4h::restoreStoredProductDescriptions(metadata);
      dictionary = c4h::ParentageDictionary::restore(metadata);
      if (products && !dictionary) {
        err_ << "Missing Code4hep parentage dictionary in '" << filename_ << "'\n";
        exitCode_ = 1;
        return;
      }
      hasHistories = c4h::restoreProcessHistories(metadata, histories);
      for (auto const& entry : histories) {
        phv_.push_back(entry.second);
      }
    }
  }

  if (dumpPSetID_) {
    dumpParameterSetForID_(*dumpPSetID_);
    return;
  }

  c4h::EventParentage eventParentage;
  edm::ProcessHistory const* eventHistory = nullptr;
  BranchLinks parents, children;
  if (showEventParentage) {
    if (!dictionary) {
      err_ << "No Code4hep parentage dictionary is available in '" << filename_ << "'\n";
      exitCode_ = 1;
      return;
    }
    if (eventIndex_ >= reader.getEntries("events")) {
      err_ << "Event index " << eventIndex_ << " is out of range in '" << filename_ << "'\n";
      exitCode_ = 1;
      return;
    }
    try {
      auto const event = reader.readEvent(eventIndex_);
      eventParentage = c4h::restoreEventParentage(event, *dictionary);
      // Parentage-only metadata has no process configurations to select among.
      if (hasHistories || event.getParameter<std::vector<std::string>>(c4h::eventProcessHistoryKey)) {
        eventHistory = histories.getMapped(c4h::readHistoryID(event, c4h::eventProcessHistoryKey, histories));
      }
    } catch (std::exception const& ex) {
      err_ << "Could not read parentage for event index " << eventIndex_ << " in '" << filename_ << "': "
           << ex.what() << '\n';
      exitCode_ = 1;
      return;
    }
    for (auto const& record : eventParentage.records) {
      if (auto const* parentage = dictionary->find(record.parentageID())) {
        auto const& branches = parentage->parents();
        parents[record.branchID()].insert(branches.begin(), branches.end());
        if (extendedDescendants_) {
          for (auto const& parent : branches) {
            children[parent].insert(record.branchID());
          }
        }
      }
    }
  }

  if (!products && !hasHistories && !hasParameterSets && !dictionary) {
    out_ << "File has no persisted Code4hep provenance\n";
    return;
  }

  // Sort by reduced history ID for a stable order across hardware differences.
  std::ranges::stable_sort(phv_, {}, [](auto const& history) {
    auto copy = history;
    copy.reduce();
    return copy.id();
  });
  for (auto const& history : phv_) {
    for (auto const& process : history) {
      phc_.push_back(process);
    }
  }
  edm::sort_all(phc_);
  phc_.erase(std::unique(phc_.begin(), phc_.end()), phc_.end());

  ProcessSimpleIDsType const& processSimpleIDs = dumpProcessHistory_();
  std::map<std::string, unsigned int> eventProcessIDs;
  if (eventHistory) {
    for (auto const& process : *eventHistory) {
      eventProcessIDs.emplace(process.processName(), processSimpleIDs.at(process.id()));
    }
  }

  if (showEventParentage) {
    out_ << formatHeader("Dependencies for event index " + std::to_string(eventIndex_)) << std::endl;
  }

  if (products) {
    out_ << formatHeader("Producers with data in file") << std::endl;
  }

  ModuleToIdBranches moduleToIdBranches;
  std::map<std::string, bool> emptyProcessPSets;
  for (auto const& processConfig : phc_) {
    auto& allEmpty = emptyProcessPSets.try_emplace(processConfig.processName(), true).first->second;
    auto const* processParameterSet = findFileParameterSet_(processConfig.parameterSetID());
    allEmpty = allEmpty && processParameterSet && processParameterSet->empty();
    if (!processParameterSet) {
      ++errorCount_;
      errorLog_ << "Missing process ParameterSet " << processConfig.parameterSetID() << " for "
                << processConfig.processName() << std::endl;
      continue;
    }
    if (!products || processParameterSet->empty()) {
      continue;
    }
    for (auto const& [id, product] : *products) {
      auto const& fields = product.fields;
      if (fields[c4h::kProcessName] != processConfig.processName() || fields[c4h::kCollectionName].empty()) {
        continue;
      }
      std::string moduleLabel = fields[c4h::kModuleLabel];
      if (moduleLabel == source) {
        moduleLabel = input;
      } else if (moduleLabel == triggerResults) {
        moduleLabel = triggerPaths;
      }

      auto const entry = processParameterSet->psetTable().find(moduleLabel);
      if (entry != processParameterSet->psetTable().end() && entry->second.isTracked()) {
        std::string idText;
        entry->second.id().toString(idText);
        auto& moduleInformation =
            moduleToIdBranches[{fields[c4h::kProcessName], fields[c4h::kModuleLabel]}][idText];
        moduleInformation.processSimpleIDs.insert(processSimpleIDs.at(processConfig.id()));
        moduleInformation.products.emplace(std::make_pair(branchName(product), id), &product);
      }
    }
  }

  // A stored product can have no corresponding module configuration (for example, an input alias).
  if (products) {
    for (auto const& [id, product] : *products) {
      auto const& fields = product.fields;
      if (fields[c4h::kCollectionName].empty()) {
        continue;
      }
      auto& byPSet = moduleToIdBranches[{fields[c4h::kProcessName], fields[c4h::kModuleLabel]}];
      auto const active = eventProcessIDs.find(fields[c4h::kProcessName]);
      bool const needsEventGroup = active != eventProcessIDs.end() &&
                                   std::ranges::none_of(byPSet, [&](auto const& group) {
                                     return group.second.processSimpleIDs.count(active->second) != 0;
                                   });
      if (byPSet.empty() || byPSet.begin()->first.empty() || needsEventGroup) {
        auto& fallback = byPSet[""];
        fallback.products.emplace(std::make_pair(branchName(product), id), &product);
        if (active != eventProcessIDs.end()) {
          fallback.processSimpleIDs.insert(active->second);
        }
      }
    }
  }

  auto const describeBranch = [&](std::ostream& os, edm::BranchID id) {
    if (products) {
      auto const product = products->find(id);
      if (product != products->end()) {
        auto const& fields = product->second.fields;
        os << fields[c4h::kFullClassName] << ' ' << fields[c4h::kModuleLabel] << ':' << fields[c4h::kInstance]
           << ':' << fields[c4h::kProcessName];
        return;
      }
    }
    os << "BranchID " << id << " <label unavailable>";
  };

  auto const printParentage = [&](std::ostream& os, edm::BranchID id) {
    os << "  ";
    describeBranch(os, id);
    auto const record = eventParentage.records.find(edm::ProductProvenance(id));
    if (record == eventParentage.records.end()) {
      os << " <unknown boundary: no provenance record>";
    } else if (!record->parentageID().isValid()) {
      os << " <" << c4h::noRecordedParents << '>';
    } else {
      os << " ParentageID " << record->parentageID();
    }
    os << '\n';
  };

  std::map<std::string, std::vector<std::string>> nonCode4hepModules;
  std::set<std::string> explainedProcesses;
  for (auto const& item : moduleToIdBranches) {
    std::ostringstream sout;
    auto const& processName = item.first.first;
    auto const& moduleLabel = item.first.second;
    auto const empty = emptyProcessPSets.find(processName);
    bool const nonCode4hep = empty != emptyProcessPSets.end() && empty->second;
    if (nonCode4hep && dontPrintProducts_ && !showEventParentage) {
      if (std::ranges::all_of(findMatch_, [&](auto const& text) {
            return moduleLabel.find(text) != std::string::npos || processName.find(text) != std::string::npos;
          })) {
        nonCode4hepModules[processName].push_back(moduleLabel);
      }
      continue;
    }
    sout << "Module: " << moduleLabel << " " << processName << std::endl;
    IdToBranches const& idToBranches = item.second;
    auto const active = eventProcessIDs.find(processName);
    for (auto const& idBranch : idToBranches) {
      auto const& psetID = idBranch.first;
      auto const& moduleInformation = idBranch.second;

      sout << " Process: " << processName;
      for (auto const& simpleID : moduleInformation.processSimpleIDs) {
        sout << " [" << simpleID << "]";
      }
      sout << std::endl;
      if (!psetID.empty()) {
        sout << " PSet id:" << psetID << std::endl;
      }
      if (!dontPrintProducts_) {
        sout << " products: {" << std::endl;
        for (auto const& [identity, product] : moduleInformation.products) {
          auto const& [name, id] = identity;
          sout << "  " << name << " BranchID " << id << " (podio collection: "
               << product->fields[c4h::kCollectionName] << ')';
          for (auto const& alias : product->aliases) {
            sout << " alias: " << alias;
          }
          sout << std::endl;
        }
        sout << " }" << std::endl;
      }
      if (psetID.empty()) {
        if (!nonCode4hep) {
          sout << " parameters: unavailable" << std::endl;
        }
      } else if (auto const* pset = findFileParameterSet_(edm::ParameterSetID(psetID))) {
        sout << " parameters: ";
        PSetPrinter(fileParameterSets_, errorCount_).print(sout, *pset, " ");
        sout << std::endl;
      } else {
        ++errorCount_;
        errorLog_ << "No ParameterSetID for " << psetID << std::endl;
        sout << " parameters: unavailable\n";
      }
      if (showEventParentage &&
          (!eventHistory || (active != eventProcessIDs.end() &&
                             (psetID.empty() || moduleInformation.processSimpleIDs.count(active->second))))) {
        if (moduleInformation.processSimpleIDs.size() > 1 && active != eventProcessIDs.end()) {
          sout << " Event process: " << processName << " [" << active->second << "]\n";
        }
        BranchIDs roots;
        for (auto const& [identity, product] : moduleInformation.products) {
          roots.insert(originalBranchID(identity.second, *product));
        }
        BranchIDs unavailable;
        for (auto const& root : roots) {
          if (!parents.count(root)) {
            unavailable.insert(root);
          }
        }
        auto const printEntries = [&](std::string_view heading, BranchIDs const& entries) {
          sout << ' ' << heading << ": {\n";
          for (auto const& id : entries) {
            printParentage(sout, id);
          }
          sout << " }\n";
        };
        if (showDependencies_) {
          BranchIDs entries;
          for (auto const& root : roots) {
            auto const direct = parents.find(root);
            if (direct != parents.end()) {
              entries.insert(direct->second.begin(), direct->second.end());
            }
          }
          printEntries("dependencies", entries);
        }
        if (extendedAncestors_) {
          printEntries("Ancestors", reachableBranches(parents, roots));
        }
        if (extendedDescendants_) {
          printEntries("Descendants", reachableBranches(children, roots));
        }
        if (!unavailable.empty()) {
          printEntries("Product parentage status", unavailable);
        }
      }
    }  // end loop over PSetIDs
    if (matchToFindMatch_(sout.str())) {
      if (nonCode4hep && explainedProcesses.insert(processName).second) {
        out_ << "Process " << processName << " is not a Code4hep process, so no module configurations are available.\n";
      }
      out_ << sout.str() << std::endl;
    }
  }  // end loop over module label/process

  for (auto const& [process, labels] : nonCode4hepModules) {
    out_ << "\n\n    Process " << process << " is not a Code4hep process, so no module configurations are available.\n"
         << "    Modules (podio collection names) with products from this process:\n\n";
    for (auto const& label : labels) {
      out_ << "      " << label << '\n';
    }
    out_ << '\n';
  }

  if (products && showOtherModules_) {
    out_ << formatHeader("Other Modules") << std::endl;
    dumpOtherModulesHistory_(moduleToIdBranches);
  } else if (!products) {
    out_ << formatHeader("All Modules") << std::endl;
    dumpOtherModulesHistory_(moduleToIdBranches);
  }

  if (!excludeESModules_) {
    out_ << formatHeader("EventSetup") << std::endl;
    dumpEventSetupHistory_();
  }

  if (showTopLevelPSets_) {
    out_ << formatHeader("Top Level PSets") << std::endl;
    dumpTopLevelPSetsHistory_();
  }
  if (errorCount_ != 0) {
    exitCode_ = 1;
  }
}

static char const* const kSortOpt = "sort";
static char const* const kSortCommandOpt = "sort,s";
static char const* const kDependenciesOpt = "dependencies";
static char const* const kDependenciesCommandOpt = "dependencies,d";
static char const* const kExtendedAncestorsOpt = "extendedAncestors";
static char const* const kExtendedAncestorsCommandOpt = "extendedAncestors,x";
static char const* const kExtendedDescendantsOpt = "extendedDescendants";
static char const* const kExtendedDescendantsCommandOpt = "extendedDescendants,c";
static char const* const kEventOpt = "event";
static char const* const kExcludeESModulesOpt = "excludeESModules";
static char const* const kExcludeESModulesCommandOpt = "excludeESModules,e";
static char const* const kShowAllModulesOpt = "showAllModules";
static char const* const kShowAllModulesCommandOpt = "showAllModules,a";
static char const* const kFindMatchOpt = "findMatch";
static char const* const kFindMatchCommandOpt = "findMatch,f";
static char const* const kDontPrintProductsOpt = "dontPrintProducts";
static char const* const kDontPrintProductsCommandOpt = "dontPrintProducts,p";
static char const* const kShowTopLevelPSetsOpt = "showTopLevelPSets";
static char const* const kShowTopLevelPSetsCommandOpt = "showTopLevelPSets,t";
static char const* const kShowHistoryIDOpt = "showHistoryID";
static char const* const kHelpOpt = "help";
static char const* const kHelpCommandOpt = "help,h";
static char const* const kFileNameOpt = "input-file";
static char const* const kDumpPSetIDOpt = "dumpPSetID";
static char const* const kDumpPSetIDCommandOpt = "dumpPSetID,i";

int c4h::provDump(int argc, char const* const* argv, std::ostream& out, std::ostream& err) {
  using namespace boost::program_options;

  std::string descString(argv[0]);
  descString += " [options] <filename>";
  descString += "\nAllowed options";
  options_description desc(descString);

  // clang-format off
  desc.add_options()(kHelpCommandOpt, "show help message")(kSortCommandOpt, "alphabetially sort EventSetup components")(
      kDependenciesCommandOpt, "print direct dependencies for the selected event")(
      kExtendedAncestorsCommandOpt, "print direct and indirect ancestors for the selected event")(
      kExtendedDescendantsCommandOpt,
      "print direct and indirect descendants for the selected event")(
      kEventOpt, value<std::string>(), "zero-based event index for -d, -x, or -c (default: 0)")(
      kExcludeESModulesCommandOpt, "do not print ES module information")(
      kShowAllModulesCommandOpt, "show all modules (not just those that created data in the file)")(
      kShowTopLevelPSetsCommandOpt, "show all top level PSets")
    (kShowHistoryIDOpt, "show process history and configuration IDs")(
      kFindMatchCommandOpt,
      boost::program_options::value<std::vector<std::string>>(),
      "show only modules whose information contains the matching string (or all the matching strings, this option can "
      "be repeated with different strings)")(kDontPrintProductsCommandOpt, "do not print products produced by module")(
      kDumpPSetIDCommandOpt,
      value<std::string>(),
      "print the parameter set associated with the parameter set ID string (and print nothing else)");
  // clang-format on

  //we don't want users to see these in the help messages since this
  // name only exists since the parser needs it
  options_description hidden;
  hidden.add_options()(kFileNameOpt, value<std::string>(), "file name");

  //full list of options for the parser
  options_description cmdline_options;
  cmdline_options.add(desc).add(hidden);

  positional_options_description p;
  p.add(kFileNameOpt, -1);

  variables_map vm;
  try {
    store(command_line_parser(argc, argv).options(cmdline_options).positional(p).run(), vm);
    notify(vm);
  } catch (error const& iException) {
    err << iException.what() << std::endl;
    return 1;
  }

  if (vm.count(kHelpOpt)) {
    out << desc << std::endl;
    return 0;
  }

  bool sort = false;
  if (vm.count(kSortOpt)) {
    sort = true;
  }

  bool showDependencies = false;
  if (vm.count(kDependenciesOpt)) {
    showDependencies = true;
  }

  bool extendedAncestors = false;
  if (vm.count(kExtendedAncestorsOpt)) {
    extendedAncestors = true;
  }

  bool extendedDescendants = false;
  if (vm.count(kExtendedDescendantsOpt)) {
    extendedDescendants = true;
  }

  bool excludeESModules = false;
  if (vm.count(kExcludeESModulesOpt)) {
    excludeESModules = true;
  }

  bool showAllModules = false;
  if (vm.count(kShowAllModulesOpt)) {
    showAllModules = true;
  }

  bool showTopLevelPSets = false;
  if (vm.count(kShowTopLevelPSetsOpt)) {
    showTopLevelPSets = true;
  }

  bool showHistoryID = false;
  if (vm.count(kShowHistoryIDOpt)) {
    showHistoryID = true;
  }

  std::string fileName;
  if (vm.count(kFileNameOpt)) {
    try {
      fileName = vm[kFileNameOpt].as<std::string>();
    } catch (boost::bad_any_cast const& e) {
      out << e.what() << std::endl;
      return 2;
    }
  } else {
    out << "Data file not specified." << std::endl;
    out << desc << std::endl;
    return 2;
  }

  std::optional<edm::ParameterSetID> dumpPSetID;
  if (vm.count(kDumpPSetIDOpt)) {
    auto const& text = vm[kDumpPSetIDOpt].as<std::string>();
    if (text.size() != 32 || text.find_first_not_of("0123456789abcdef") != std::string::npos) {
      err << "--dumpPSetID requires 32 lowercase hexadecimal characters\n";
      return 1;
    }
    dumpPSetID.emplace(text);
  }

  std::size_t eventIndex = 0;
  if (vm.count(kEventOpt)) {
    auto const& text = vm[kEventOpt].as<std::string>();
    auto const end = text.data() + text.size();
    auto const [ptr, ec] = std::from_chars(text.data(), end, eventIndex);
    if (ec != std::errc{} || ptr != end) {
      err << "--event requires a nonnegative integer index\n";
      return 1;
    }
    if (!(showDependencies || extendedAncestors || extendedDescendants) || vm.count(kDumpPSetIDOpt)) {
      err << "--event requires -d, -x, or -c and cannot be used with --dumpPSetID\n";
      return 1;
    }
  }

  std::vector<std::string> findMatch;
  if (vm.count(kFindMatchOpt)) {
    try {
      findMatch = vm[kFindMatchOpt].as<std::vector<std::string>>();
    } catch (boost::bad_any_cast const& e) {
      out << e.what() << std::endl;
      return 2;
    }
  }

  bool dontPrintProducts = false;
  if (vm.count(kDontPrintProductsOpt)) {
    dontPrintProducts = true;
  }

  ProvenanceDumper dumper(fileName,
                          showDependencies,
                          extendedAncestors,
                          extendedDescendants,
                          eventIndex,
                          excludeESModules,
                          showAllModules,
                          showTopLevelPSets,
                          showHistoryID,
                          findMatch,
                          dontPrintProducts,
                          dumpPSetID,
                          sort,
                          out,
                          err);
  int exitCode(0);
  try {
    dumper.dump();
    exitCode = dumper.exitCode();
  } catch (cms::Exception const& x) {
    err << "cms::Exception caught\n";
    err << x.what() << '\n';
    exitCode = 2;
  } catch (std::exception& x) {
    err << "std::exception caught\n";
    err << x.what() << '\n';
    exitCode = 3;
  } catch (...) {
    err << "Unknown exception caught\n";
    exitCode = 4;
  }

  dumper.printErrors(err);
  return exitCode;
}
