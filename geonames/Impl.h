// ======================================================================
/*!
 * \brief Implementation details
 */
// ======================================================================

#pragma once

#include "AutoCompleteIndex.h"
#include "Engine.h"
#include "LocationPriorities.h"
#include <boost/atomic.hpp>
#include <boost/locale.hpp>
#include <boost/regex.hpp>
#include <gis/LandCover.h>
#include <gis/TimeZoneFinder.h>
#include <locus/Query.h>
#include <macgyver/AsyncTaskGroup.h>
#include <macgyver/Cache.h>
#include <macgyver/CacheStats.h>
#include <macgyver/DateTime.h>
#include <macgyver/Geometry.h>
#include <macgyver/NearTree.h>
#include <macgyver/PostgreSQLConnection.h>
#include <spine/Location.h>
#include <spine/Table.h>
#include <unicode/uscript.h>
#include <cstddef>
#include <functional>
#include <iterator>
#include <libconfig.h++>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <pqxx/pqxx>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Locus
{
class QueryOptions;
}  // namespace Locus

namespace Fmi
{
class AsyncTask;
class CharsetConverter;
class DEM;
template <typename ObjectType>
class WorkerPool;
}  // namespace Fmi

namespace SmartMet
{
namespace Engine
{
namespace Geonames
{
// ----------------------------------------------------------------------
/*!
 * \brief NearTree distance calculations for Spine::LocationPtr
 */
// ----------------------------------------------------------------------

struct LocationPtrDistance
{
  double operator()(const Spine::LocationPtr& loc1, const Spine::LocationPtr& loc2) const
  {
    return Fmi::Geometry::GeoDistance(
               loc1->longitude, loc1->latitude, loc2->longitude, loc2->latitude) /
           1000.0;
  }
};

// ----------------------------------------------------------------------
/*!
 * \brief Implementation hiding details for Locus
 */
// ----------------------------------------------------------------------

class Engine::Impl
{
 public:
  using Municipalities = std::map<int, std::string>;

  using Translations = std::map<std::string, std::string>;

  using Countries = std::map<std::string, std::string>;
  using AlternateCountries = std::map<std::string, Translations>;

  using AlternateNames = std::map<Spine::GeoId, Translations>;
  using AlternateMunicipalities = std::map<int, Translations>;

  using GeoIdMap = std::map<Spine::GeoId, Spine::LocationPtr*>;   // map from
                                                                  // geoid to
                                                                  // location
  using KeywordMap = std::map<std::string, Spine::LocationList>;  // geoids belonging to
                                                                  // keywords

  using GeoTree = Fmi::NearTree<Spine::LocationPtr, LocationPtrDistance>;
  using GeoTreePtr = std::unique_ptr<GeoTree>;
  using GeoTreeMap = std::map<std::string, GeoTreePtr>;  // nearest point searches

  // default name search trees per keyword.
  // Backed by AutoCompleteIndex (compact, array-based) rather than a ternary
  // tree; the alias name is kept so the surrounding code is unchanged.
  using TernaryTree = AutoCompleteIndex<const Spine::Location>;
  using TernaryTreePtr = std::shared_ptr<TernaryTree>;
  using TernaryTreeMap = std::map<std::string, TernaryTreePtr>;

  // alternate language search trees per language per keyword
  using TernaryTreeMapPtr = std::shared_ptr<TernaryTreeMap>;
  using LangTernaryTreeMap = std::map<std::string, TernaryTreeMapPtr>;

  // From search hash key to result
  using NameSearchCache = Fmi::Cache::Cache<std::size_t, Spine::LocationList>;

  // DEM elevation and land cover of a coordinate. Looking these up touches a
  // different file for practically every location of a large keyword, hence
  // the values are cached by coordinate. Keywords may change, coordinates do not.
  struct Terrain
  {
    float dem;
    Fmi::LandCover::Type covertype;
  };
  using TerrainCache = Fmi::Cache::Cache<std::pair<float, float>, Terrain>;

  ~Impl();
  Impl(std::string configfile, bool reloading);

  Impl() = delete;
  Impl(const Impl& other) = delete;
  Impl& operator=(const Impl& other) = delete;
  Impl(Impl&& other) = delete;
  Impl& operator=(Impl&& other) = delete;

  void init(bool first_construction);

  std::size_t hash_value() const;

  // DEM elevation for a coordinate
  std::shared_ptr<Fmi::DEM> dem() const;
  std::shared_ptr<Fmi::LandCover> landCover() const;

  double elevation(double lon, double lat) const;
  double elevation(double lon, double lat, unsigned int maxdemresolution) const;
  unsigned int maxDemResolution() const { return itsMaxDemResolution; }
  Fmi::LandCover::Type coverType(double lon, double lat) const;

  // Cached elevation and cover type for a location coordinate
  Terrain terrain(float lon, float lat) const;

  // Reuse the terrain cache of the previous instance if the DEM settings are unchanged
  void inheritTerrainCache(const Impl& theOther);

  Spine::LocationList suggest(const std::string& pattern,
                              const std::function<bool(const Spine::LocationPtr&)>& predicate,
                              const std::string& lang,
                              const std::string& keyword,
                              unsigned int page,
                              unsigned int maxresults,
                              bool duplicates) const;

  std::vector<Spine::LocationList> suggest(
      const std::string& pattern,
      const std::function<bool(const Spine::LocationPtr&)>& predicate,
      const std::vector<std::string>& languages,
      const std::string& keyword,
      unsigned int page,
      unsigned int maxresults,
      bool duplicates) const;

  Spine::LocationList name_search(const Locus::QueryOptions& theOptions,
                                  const std::string& theName);

  Spine::LocationList lonlat_search(const Locus::QueryOptions& theOptions,
                                    float theLongitude,
                                    float theLatitude,
                                    float theRadius);

  Spine::LocationList id_search(const Locus::QueryOptions& theOptions, int theId);

  Spine::LocationList keyword_search(const Locus::QueryOptions& theOptions,
                                     const std::string& theKeyword);

  // Priority sort of locations
  void sort(Spine::LocationList& theLocations) const;

  void translate(Spine::LocationPtr& loc, const std::string& lang) const;

  void translate(Spine::LocationList& locs, const std::string& lang) const;

  std::string translate_country(const std::string& iso2, const std::string& lang = "fi") const;

  bool prioritySortPtr(Spine::LocationPtr* a, Spine::LocationPtr* b) const;
  bool prioritySort(const Spine::LocationPtr& a, const Spine::LocationPtr& b) const;
  // Total-order variant of prioritySort (adds iso2/geoid tiebreakers) so the
  // non-stable std::partial_sort used on the suggest hot path yields a
  // deterministic ordering matching the previous stable list sort.
  bool prioritySortTotal(const Spine::LocationPtr& a, const Spine::LocationPtr& b) const;
  // Order `locs` so the (page+1)*maxresults highest-priority results come first,
  // discarding the tail that paging would drop. Full sort when maxresults==0.
  void partial_priority_sort(Spine::LocationList& locs,
                             unsigned int page,
                             unsigned int maxresults) const;

  Spine::LocationList to_locationlist(const Locus::Query::return_type& theList) const;

  std::unique_ptr<Spine::Table> name_cache_status() const;

  void shutdown();

  bool isSuggestReady() const;

  Fmi::Cache::CacheStatistics getCacheStats() const;

  void assign_priorities(Spine::LocationList& locs) const;

  /**
   * @brief Check if geonames data has been updated since loading
   */
  bool isGeonamesUpdated();

  /**
   * @brief Check for next autoreload check time if enabled
   *
   * @param incr Increment in minutes (used to avoid check too soon after actual reload)
   *
   * @return Fmi::LocalDateTime if enabled, otherwise std::nullopt
   */
  std::optional<Fmi::DateTime> nextAutoreloadCheckTime(unsigned incr = 5) const;

  // Build the coordinate to timezone search structure from the timezones settings
  std::unique_ptr<Fmi::TimeZoneFinder> createTimeZoneFinder() const;

  bool is_autoreload_enabled() const { return itsAutoReloadInterval > 0; }

  bool itsReady = false;
  bool itsReloading = false;
  bool itsReloadOK = false;

  std::string itsReloadError;
  GeoTreeMap itsGeoTrees;

 private:
  // Remove underscores if requested and so on
  std::string preprocess_name(const std::string& name) const;

  // Convert an autocomplete name to all possible partial unaccented matches
  std::set<std::string> to_treewords(const std::string& name, const std::string& area) const;
  void add_treewords(std::set<std::string>& words,
                     const std::string& name,
                     const std::string& area) const;
  std::string iconvName(const std::string& name) const;

  // Convert an autocomplete name to all possible unaccented matches
  std::string to_treeword(const std::string& name) const;
  std::string to_treeword(const std::string& name, const std::string& area) const;

  void translate_name(Spine::Location& loc, const std::string& lang) const;
  void translate_area(Spine::Location& loc, const std::string& lang) const;

  void initSuggest(bool threaded);
  void initDEM();
  void initLandCover();

  const libconfig::Setting& lookup_database(const std::string& setting,
                                            const std::string& name) const;

  bool itsVerbose = false;
  bool itsDatabaseDisabled = false;
  bool itsAutocompleteDisabled = false;
  bool itsStrict = true;
  bool itsRemoveUnderscores = false;
  const std::string itsConfigFile;
  libconfig::Config itsConfig;

  Spine::LocationList itsLocations;

  Countries itsCountries;
  AlternateCountries itsAlternateCountries;
  Municipalities itsMunicipalities;
  AlternateNames itsAlternateNames;
  AlternateMunicipalities itsAlternateMunicipalities;
  GeoIdMap itsGeoIdMap;
  KeywordMap itsKeywords;
  TernaryTreeMap itsTernaryTrees;
  LangTernaryTreeMap itsLangTernaryTreeMap;

  // priority info

  using Priorities = std::map<std::string, int>;
  using FeaturePriorities = std::map<std::string, Priorities>;

  int itsNameMatchPriority = 50;
  LocationPriorities itsLocationPriorities;

  // area specifiers per country (and country "default"). If nothing is set

  using AreaSpecifiers = std::map<std::string, std::vector<std::string>>;  // US --> [ADM1,ISO2] etc
  AreaSpecifiers itsAreaSpecifiers;

  // Expected writing script per language, from 'language_scripts' in the
  // configuration file. Alternate names not written in the expected script are
  // discarded. Empty by default, so the check is off unless configured.
  std::map<std::string, UScriptCode> itsLanguageScripts;

  boost::atomic<bool> itsSuggestReadyFlag{false};

  // security
  std::vector<boost::regex> itsForbiddenNamePatterns;

  // caches

 public:
  NameSearchCache itsNameSearchCache;

 private:
  // locale handling for autocomplete

  using Collator = boost::locale::collator<char>;

  boost::locale::generator itsLocaleGenerator;

  std::locale itsLocale;
  const Collator* itsCollator = nullptr;  // perhaps should delete in destructor?

  bool itsAsciiAutocomplete = false;
  std::unique_ptr<Fmi::CharsetConverter> utf8_to_latin1;

  /// Converters to UTF-8 from possible fallback charsets
  std::vector<std::shared_ptr<Fmi::CharsetConverter>> fallback_converters;

  // DEM data
  std::shared_ptr<Fmi::DEM> itsDEM;
  unsigned int itsMaxDemResolution = 0;  // allow highest possible resolution

  // LandCover data
  std::shared_ptr<Fmi::LandCover> itsLandCover;

  // Terrain values by coordinate, shared with the next instance on reload.
  // The settings identify the data the cached values were computed from.
  std::shared_ptr<TerrainCache> itsTerrainCache = std::make_shared<TerrainCache>();
  std::string itsTerrainSettings;

  // Hash value
  std::size_t itsHashValue = 0;

  // We store these as data members to avoid calling libconfig which
  // uses exceptions for normal control flow

  std::string itsUser;
  std::string itsHost;
  std::string itsPass;
  std::string itsDatabase;
  std::string itsPort;

  Fmi::AsyncTaskGroup tg1;
  std::shared_ptr<Fmi::AsyncTask> initSuggestTask;

  std::unique_ptr<Fmi::WorkerPool<Locus::Query>> query_worker_pool;

  void read_config();
  void read_config_areaspecifiers();
  void read_config_priorities();
  void read_config_prioritymap(const std::string& partname, Priorities& priomap);
  void read_config_language_scripts();
  void setup_fallback_encodings();

  void read_config_security();

  std::optional<std::size_t> read_database_hash_value(
      const Fmi::Database::PostgreSQLConnection& conn) const;

  void read_countries(const Fmi::Database::PostgreSQLConnection& conn);
  void read_alternate_countries(const Fmi::Database::PostgreSQLConnection& conn);
  void read_municipalities(const Fmi::Database::PostgreSQLConnection& conn);
  void read_alternate_geonames(const Fmi::Database::PostgreSQLConnection& conn);
  std::string alternate_geonames_sql() const;
  bool wrong_script_for_language(const std::string& lang, const std::string& name) const;
  void read_alternate_municipalities(const Fmi::Database::PostgreSQLConnection& conn);
  void read_geonames(const Fmi::Database::PostgreSQLConnection& conn);

  void build_geoid_map();
  void read_keywords(const Fmi::Database::PostgreSQLConnection& conn);

  void build_geotrees();
  void build_ternarytrees();
  void build_lang_ternarytrees();
  void build_lang_ternarytrees_all();
  void build_lang_ternarytrees_keywords();
  void build_lang_ternarytrees_one_keyword(const std::string& keyword,
                                           const Spine::LocationList& locs);

  Spine::LocationPtr extract_geoname(const pqxx::result::const_iterator& row) const;
  std::string extract_area(const std::string& iso2,
                           const std::string& country,
                           int munip,
                           const std::string& admin1) const;
  const std::string* find_municipality(int munip) const;

  Spine::LocationList suggest_one_keyword(const std::string& pattern,
                                          const std::string& lang,
                                          const std::string& keyword,
                                          const TernaryTreePtr& tree) const;

  void add_exact_match_bonus(SmartMet::Spine::LocationList& locs,
                             const std::string& name,
                             const std::string& lang,
                             int bonus) const;

  /**
   *  @brief Autoreload check interval in minutes (0 = disabled)
   */
  unsigned itsAutoReloadInterval = 0;

  /**
   * @brief How soon after loading reload is allowed
   *
   * This is used to avoid immediate reloads too soon after a successful reload
   */
  unsigned itsAutoReloadLimit = 5;

  Fmi::DateTime startTime;

};  // Impl

}  // namespace Geonames
}  // namespace Engine
}  // namespace SmartMet

// ======================================================================
