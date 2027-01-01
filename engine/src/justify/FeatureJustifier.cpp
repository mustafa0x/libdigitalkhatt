#include <digitalkhatt/justify/FeatureJustifier.h>

#include <digitalkhatt/core/Regex16.h>
#include <digitalkhatt/core/tajweed/tajweed_service.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <iomanip>
#include <map>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <hb-ot.h>

#include "hb-buffer.hh"
#include "hb-font.hh"

#include "FeatureJustifierInternal.h"
#include "JustificationShaping.h"
#include "OldMadinahGaps.h"

namespace digitalkhatt::justify {
namespace {

using digitalkhatt::makeRegex16;
using digitalkhatt::Regex16;
using digitalkhatt::Regex16Match;
using digitalkhatt::replaceAll;
using digitalkhatt::TextString;
using digitalkhatt::TextView;
using std::map;
using std::max;
using std::min;
using std::set;
using std::vector;

// Drops every occurrence of any character in charsToDrop, mirroring
// QString::remove(QRegularExpression("[...]")) / QString::remove(QChar) on a
// plain character class (no quantifiers involved).
TextString removeChars(TextView text, TextView charsToDrop) {
  TextString result;
  result.reserve(text.size());
  for (char16_t ch : text) {
    if (charsToDrop.find(ch) == TextView::npos) result.push_back(ch);
  }
  return result;
}

// Drops every occurrence of the literal substring, mirroring QString::replace(substr, "").
TextString removeSubstring(TextView text, TextView substr) {
  TextString result{text};
  size_t pos = result.find(substr);
  while (pos != TextString::npos) {
    result.erase(pos, substr.size());
    pos = result.find(substr, pos);
  }
  return result;
}

// Mirrors QString::arg(...): each call substitutes every occurrence of the
// next %N marker (so a repeated marker like "%1 ... %1" gets the same value
// everywhere), letting the kashida/alternate patterns below be assembled from
// the same named character-class variables the original Qt code used.
TextString formatPattern(TextView tmpl, TextView a1) {
  return replaceAll(TextString(tmpl), u"%1", a1);
}
TextString formatPattern(TextView tmpl, TextView a1, TextView a2) {
  return replaceAll(formatPattern(tmpl, a1), u"%2", a2);
}
TextString formatPattern(TextView tmpl, TextView a1, TextView a2, TextView a3) {
  return replaceAll(formatPattern(tmpl, a1, a2), u"%3", a3);
}

using runtime::analyzeLineForJust;
using runtime::AppliedResult;
using runtime::contains;
using runtime::getWidth;
using runtime::JustInfo;
using runtime::JustResultByLine;
using runtime::LineTextInfo;
using runtime::shapeLine;
using runtime::shrinkFeatureName;
using runtime::SpaceType;
using runtime::spacingBase;
using runtime::StretchType;
using runtime::SubWordCharIndex;
using runtime::SubWordInfo;
using runtime::TextFontFeatures;
using runtime::tryApplyFeatures;
using runtime::WordInfo;

constexpr int FONTSIZE = runtime::kFontSize;

static const TextString rightNoJoinLetters = u"آاٱأإدذرزوؤءة";
static const TextString dualJoinLetters = u"بتثجحخسشصضطظعغفقكلمنهيئى";

struct SubWordsMatch {
  vector<int> subWordIndexes;
  vector<vector<Regex16Match>> matches;
};

static SubWordsMatch matchSubWords(const WordInfo& wordInfo, std::span<const Regex16> regExprs) {
  SubWordsMatch result;

  for (int subIndex = 0; subIndex < static_cast<int>(wordInfo.subwords.size()); subIndex++) {
    const auto& subWord = wordInfo.subwords[subIndex];

    result.matches.push_back({});

    auto& subWordMatches = result.matches.back();

    for (const auto& regExpr : regExprs) {
      int offset = 0;
      while (offset <= static_cast<int>(subWord.baseText.size())) {
        auto match = regExpr.match(subWord.baseText, offset);
        if (!match.hasMatch()) break;
        subWordMatches.push_back(match);
        const int nextOffset = match.end();
        offset = nextOffset > offset ? nextOffset : offset + 1;
      }
    }

    if (subWordMatches.size() > 0) {
      result.subWordIndexes.push_back(subIndex);
    }
  }

  return result;
}

struct Appliedfeature {
  TextFontFeatures feature;
  int (*calcNewValue)(int, int);
};

static vector<TextFontFeatures> mergeFeatures(const vector<TextFontFeatures>& prevFeatures, const vector<Appliedfeature>& newFeatures) {
  vector<TextFontFeatures> mergedFeatures{prevFeatures};

  if (newFeatures.size() > 0) {
    for (auto& newFeature : newFeatures) {
      auto exist = std::find_if(mergedFeatures.begin(), mergedFeatures.end(), [&newFeature](const TextFontFeatures& x) { return x.name == newFeature.feature.name; });

      if (exist != mergedFeatures.end()) {
        exist->value = newFeature.calcNewValue != nullptr ? newFeature.calcNewValue(exist->value, newFeature.feature.value) : newFeature.feature.value;
      } else {
        auto cloneNewFeature = TextFontFeatures{
            .name = newFeature.feature.name,
            .value = newFeature.calcNewValue != nullptr ? newFeature.calcNewValue(0, newFeature.feature.value) : newFeature.feature.value};
        mergedFeatures.push_back(cloneNewFeature);
      }
    }
  }

  return mergedFeatures;
}

static AppliedResult applyAlternate(const LineTextInfo& lineTextInfo, JustInfo& justInfo, int wordIndex, int indexInLine) {
  const auto& lineText = lineTextInfo.lineText;
  auto tempResult{justInfo.fontFeatures};

  vector<TextFontFeatures> prevFeatures;

  AppliedResult appliedResult = AppliedResult::Forbiden;

  auto prevFeaturesIter = tempResult.find(indexInLine);

  if (prevFeaturesIter != tempResult.end()) {
    prevFeatures = prevFeaturesIter->second;

    auto cv02 = std::find_if(prevFeatures.begin(), prevFeatures.end(), [](const TextFontFeatures& x) { return x.name == "cv02"; });

    if (cv02 != prevFeatures.end() && cv02->value > 0) {
      return appliedResult;
    }
  }

  auto newFeatures = mergeFeatures(prevFeatures, {Appliedfeature{.feature = {
                                                                     .name = "cv01", .value = 1},
                                                                 .calcNewValue = [](int prev, int curr) {
                                                                   return min(prev + curr, 12);
                                                                 }}});

  tempResult.insert_or_assign(indexInLine, newFeatures);

  int fathaIndex = -1;
  if (indexInLine + 1 < static_cast<int>(lineText.size()) && lineText[indexInLine + 1] == U'\u064E') {
    fathaIndex = indexInLine + 1;
  } else if (indexInLine + 2 < static_cast<int>(lineText.size()) && lineText[indexInLine + 1] == U'\u0651' && lineText[indexInLine + 2] == U'\u064E') {
    fathaIndex = indexInLine + 2;
  }

  if (fathaIndex != -1) {
    double cv01Value = 0;
    auto ff = std::find_if(newFeatures.begin(), newFeatures.end(), [](const TextFontFeatures& x) { return x.name == "cv01"; });
    if (ff != newFeatures.end()) {
      cv01Value = ff->value;
    }

    tempResult.insert_or_assign(fathaIndex, vector<TextFontFeatures>{TextFontFeatures{.name = "cv01", .value = static_cast<double>(1 + (int)floor(cv01Value / 3))}});
  }

  appliedResult = tryApplyFeatures(wordIndex, lineTextInfo, justInfo, tempResult);

  return appliedResult;
}

static bool applyAlternatesSubWords(const LineTextInfo& lineTextInfo, JustInfo& justInfo, TextString chars, int nbLevels) {
  const auto& wordInfos = lineTextInfo.wordInfos;

  vector<SubWordsMatch> matchresult;

  // Call sites only ever pass a handful of distinct `chars` values, so cache
  // the compiled regex per value instead of paying for a fresh PCRE2 compile
  // + JIT (Regex16's copy constructor recompiles too, so this must be looked
  // up by reference, never copied out of the cache).
  static map<TextString, vector<Regex16>> regExprAltCache;
  auto cached = regExprAltCache.find(chars);
  if (cached == regExprAltCache.end()) {
    cached = regExprAltCache.emplace(chars, vector<Regex16>{makeRegex16(formatPattern(u"^.*(?<alt>[%1])$", chars))}).first;
  }
  const vector<Regex16>& regExprAlt = cached->second;

  for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
    matchresult.push_back(matchSubWords(wordInfos[wordIndex], regExprAlt));
  }

  for (int level = 1; level <= nbLevels; level++) {
    for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
      const auto& wordInfo = wordInfos[wordIndex];
      const auto& subWordsMatch = matchresult[wordIndex];

      for (int i = subWordsMatch.subWordIndexes.size() - 1; i >= 0; i--) {
        auto subWordIndex = subWordsMatch.subWordIndexes[i];
        auto matchIndex = subWordsMatch.matches[subWordIndex][0].start("alt");
        auto indexInLine = wordInfo.startIndex + wordInfo.subwords[subWordIndex].baseIndexes[matchIndex];

        auto appliedResult = applyAlternate(lineTextInfo, justInfo, wordIndex, indexInLine);

        if (appliedResult == AppliedResult::Overflow) {
          return true;
        } else if (appliedResult == AppliedResult::Forbiden) {
          continue;
        } else {
          break;
        }
      }
    }
  }
  return false;
}

static const TextString rightKashExp = TextString(u"بتثنيئ") + u"جحخ" + u"سش" + u"صض" + u"طظ" + u"عغ" + u"فق" + u"م" + u"ه";
static const TextString leftKash = TextString(u"ئبتثني") + u"جحخ" + u"طظ" + u"عغ" + u"فق" + u"ةلم" + u"رز";
static const TextString mediLeftAsendant = u"ل";
static const TextString finalAscendant = u"آادذٱأإكلهة";
static const TextString leftKashNoRaZay = removeSubstring(leftKash, u"رز");

static const auto regexBeh = vector<Regex16>{makeRegex16(u"^.+(?<k1>[بتثنيسشصض][بتثنيم]).+$")};
static const auto regexBehNonGreedy = vector<Regex16>{makeRegex16(u"^.+?(?<k1>[بتثنيسشصض][بتثنيم]).+$")};
static const auto regexFinaAscendant = vector<Regex16>{
    makeRegex16(formatPattern(u"^.*(?<k1>[%1][%2])$", rightKashExp + u"ل", finalAscendant))};
static const auto regexOldFinaAscendant = vector<Regex16>{
    makeRegex16(formatPattern(u"^.*(?<k1>[%1][%2])$", rightKashExp, finalAscendant))};
static const auto regexOtherKashidas = vector<Regex16>{
    makeRegex16(formatPattern(u".*(?<k1>[%1][رز])", rightKashExp)),
    makeRegex16(formatPattern(u".*(?<k1>[%1](?:[%2]|[%3]))", rightKashExp, mediLeftAsendant, leftKashNoRaZay)),
};
static const auto regexKaf = vector<Regex16>{makeRegex16(u"^.*(?<k1>[ك].).*$")};
static const auto regexSecondKashidaNotSameSubWord = vector<Regex16>{
    makeRegex16(u"^.+(?<k1>[بتثنيسشصض][بتثنيم]).+$"),
    makeRegex16(formatPattern(u"^.*(?<k1>[%1][آادذٱأإكلهة])$", rightKashExp)),
    makeRegex16(formatPattern(u".*(?<k1>[%1][رز])", rightKashExp)),
    makeRegex16(formatPattern(u".*(?<k1>[%1](?:[%2]|[%3]))", rightKashExp, mediLeftAsendant, leftKashNoRaZay)),
};
static const auto regexSecondKashidaSameSubWord = vector<Regex16>{
    makeRegex16(u"^.+(?<k1>[بتثنيسشصض][بتثنيم]).+"),
    makeRegex16(formatPattern(u"(?<k1>[%1][آادذٱأإكلهة])$", rightKashExp)),
    makeRegex16(formatPattern(u"(?<k1>[%1][رز])", rightKashExp)),
    makeRegex16(formatPattern(u"(?<k1>[%1](?:[%2]|[%3]))", rightKashExp, mediLeftAsendant, leftKashNoRaZay)),
};

static void DealWithDecomposition(
    int firstMatchIndex,
    int secondMatchIndex,
    const WordInfo& wordInfo,
    const SubWordInfo& subWordInfo,
    const LineTextInfo& lineTextInfo,
    vector<TextFontFeatures>& secondNewFeatures,
    vector<Appliedfeature>& firstAppliedFeatures) {
  auto firstIndexInLine = wordInfo.startIndex + firstMatchIndex;
  auto secondIndexInLine = wordInfo.startIndex + secondMatchIndex;
  auto& lineText = lineTextInfo.lineText;

  auto chark3 = lineText[firstIndexInLine];
  auto chark4 = lineText[secondIndexInLine];

  if (
      contains(u"ه", chark3) &&
      contains(u"م", chark4) &&
      subWordInfo.baseIndexes.back() == secondMatchIndex) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv11", .value = 1}});
    secondNewFeatures.push_back({.name = "cv11", .value = 1});
  } else if (
      contains(u"بتثنيئ", chark3) &&
      subWordInfo.baseIndexes[0] == firstMatchIndex &&
      contains(u"جحخ", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv12", .value = 1}});
    secondNewFeatures.push_back({.name = "cv12", .value = 1});
  } else if (
      contains(u"م", chark3) &&
      subWordInfo.baseIndexes[0] == firstMatchIndex &&
      contains(u"جحخ", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv13", .value = 1}});
    secondNewFeatures.push_back({.name = "cv13", .value = 1});
  } else if (
      contains(u"فق", chark3) &&
      subWordInfo.baseIndexes[0] == firstMatchIndex &&
      contains(u"جحخ", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv14", .value = 1}});
    secondNewFeatures.push_back({.name = "cv14", .value = 1});
  } else if (
      contains(u"ل", chark3) &&
      subWordInfo.baseIndexes[0] == firstMatchIndex &&
      contains(u"جحخ", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv15", .value = 1}});
    secondNewFeatures.push_back({.name = "cv15", .value = 1});
  } else if (
      contains(u"عغ", chark3) &&
      subWordInfo.baseIndexes[0] == firstMatchIndex &&
      (contains(u"آادذٱأإل", chark4) ||
       (contains(u"بتثنيئ", chark4) && subWordInfo.baseText.size() > 2 &&
        contains(u"سش", subWordInfo.baseText[2])))) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv16", .value = 1}});
    secondNewFeatures.push_back({.name = "cv16", .value = 1});
  } else if (contains(u"جحخ", chark3)) {
    if (
        contains(u"آادذٱأإل", chark4) ||
        (contains(u"هة", chark4) &&
         subWordInfo.baseIndexes.back() == secondMatchIndex) ||
        (contains(u"بتثنيئ", chark4) &&
         subWordInfo.baseIndexes.size() > 1 &&
         subWordInfo.baseIndexes.end()[-2] == secondMatchIndex &&
         contains(u"رزن", subWordInfo.baseText.back()))) {
      firstAppliedFeatures.push_back({.feature = {.name = "cv16", .value = 1}});
      secondNewFeatures.push_back({.name = "cv16", .value = 1});
    } else if (subWordInfo.baseIndexes[0] == firstMatchIndex && contains(u"م", chark4)) {
      firstAppliedFeatures.push_back({.feature = {.name = "cv18", .value = 1}});
      secondNewFeatures.push_back({.name = "cv18", .value = 1});
    }
  } else if (contains(u"سشصض", chark3) && contains(u"رز", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv17", .value = 1}});
    secondNewFeatures.push_back({.name = "cv17", .value = 1});
  } else if (contains(u"ل", chark3) && subWordInfo.baseIndexes[0] == firstMatchIndex && contains(u"د", chark4)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv19", .value = 1}});
    secondNewFeatures.push_back({.name = "cv19", .value = 1});
  }
}

static AppliedResult applyKashida(
    const LineTextInfo& lineTextInfo,
    JustInfo& justInfo,
    int wordIndex,
    int subWordIndex,
    int firstSubWordMatchIndex,
    int secondSubWordMacthIndex) {
  auto& wordInfos = lineTextInfo.wordInfos;
  auto& lineText = lineTextInfo.lineText;
  auto& wordInfo = wordInfos[wordIndex];
  auto& subWordInfo = wordInfo.subwords[subWordIndex];
  auto firstMatchIndex = subWordInfo.baseIndexes[firstSubWordMatchIndex];
  auto secondMatchIndex = subWordInfo.baseIndexes[secondSubWordMacthIndex];
  auto firstIndexInLine = wordInfo.startIndex + firstMatchIndex;
  auto secondIndexInLine = wordInfo.startIndex + secondMatchIndex;

  auto chark3 = lineText[firstIndexInLine];
  auto chark4 = lineText[secondIndexInLine];

  map<int, vector<TextFontFeatures>> tempResult{justInfo.fontFeatures};

  auto firstPrevFeatures = tempResult[firstIndexInLine];
  auto secondPrevFeatures = tempResult[secondIndexInLine];

  AppliedResult appliedResult = AppliedResult::Forbiden;

  auto ff = std::find_if(secondPrevFeatures.begin(), secondPrevFeatures.end(), [](const TextFontFeatures& x) { return x.name == "cv01"; });
  if (ff != secondPrevFeatures.end()) return appliedResult;

  if (
      chark4 == U'ق' &&
      subWordInfo.baseIndexes.back() == secondMatchIndex) {
    return appliedResult;
  } else if (
      chark3 == U'ل' &&
      (chark4 == U'ك' ||
       (justInfo.oldMadinah && (chark4 == U'د' || chark4 == U'ذ')) ||
       chark4 == U'ة' ||
       (chark4 == U'ه' &&
        subWordInfo.baseIndexes.back() == secondMatchIndex))) {
    return appliedResult;
  } else if (
      contains(u"ئبتثنيى", chark3) &&
      subWordInfo.baseIndexes[0] != firstMatchIndex &&
      contains(u"رز", chark4)) {
    return appliedResult;
  }

  vector<TextFontFeatures> secondNewFeatures;

  vector<Appliedfeature> firstAppliedFeatures{Appliedfeature{.feature = {.name = "cv01", .value = 1}, .calcNewValue = [](int prev, int curr) { return min(prev + curr, 6); }}};

  if (contains(u"بتثنيئ", chark3)) {
    firstAppliedFeatures.push_back({.feature = {.name = "cv10", .value = 1}});
  }

  // decomposition

  DealWithDecomposition(firstMatchIndex, secondMatchIndex, wordInfo, subWordInfo, lineTextInfo, secondNewFeatures, firstAppliedFeatures);

  auto firstNewFeatures = mergeFeatures(
      firstPrevFeatures,
      firstAppliedFeatures);

  int cv01Value = 0;

  ff = std::find_if(firstNewFeatures.begin(), firstNewFeatures.end(), [](const TextFontFeatures& x) { return x.name == "cv01"; });
  if (ff != firstNewFeatures.end()) {
    cv01Value = ff->value;
  }

  int cv02Value;

  if (contains(finalAscendant, chark4) && subWordInfo.baseIndexes.back() == secondMatchIndex) {
    cv02Value = cv01Value;
  } else {
    cv02Value = 2 * cv01Value;
  }

  secondNewFeatures.push_back({.name = "cv02", .value = static_cast<double>(cv02Value)});

  tempResult.insert_or_assign(firstIndexInLine, firstNewFeatures);
  tempResult.insert_or_assign(secondIndexInLine, secondNewFeatures);

  appliedResult = tryApplyFeatures(wordIndex, lineTextInfo, justInfo, tempResult);

  return appliedResult;
}

static AppliedResult applyKaf(
    const LineTextInfo& lineTextInfo,
    JustInfo& justInfo,
    int wordIndex,
    int subWordIndex,
    int firstSubWordMatchIndex,
    int secondSubWordMacthIndex) {
  auto& wordInfos = lineTextInfo.wordInfos;
  auto& lineText = lineTextInfo.lineText;
  auto& wordInfo = wordInfos[wordIndex];
  auto& subWordInfo = wordInfo.subwords[subWordIndex];
  auto firstMatchIndex = subWordInfo.baseIndexes[firstSubWordMatchIndex];
  auto secondMatchIndex = subWordInfo.baseIndexes[secondSubWordMacthIndex];

  auto firstIndexInLine = wordInfo.startIndex + firstMatchIndex;
  auto secondIndexInLine = wordInfo.startIndex + secondMatchIndex;

  auto chark4 = lineText[secondIndexInLine];

  map<int, vector<TextFontFeatures>> tempResult{justInfo.fontFeatures};

  auto firstPrevFeatures = tempResult[firstIndexInLine];
  auto secondPrevFeatures = tempResult[secondIndexInLine];

  if (!justInfo.oldMadinah && chark4 == U'ن') {
    for (const auto& feature : secondPrevFeatures) {
      if (feature.name == "cv01" && feature.value > 0) {
        return AppliedResult::Forbiden;
      }
    }
  }

  vector<Appliedfeature> firstAppliedFeatures{{.feature = {.name = "cv03", .value = 1}, .calcNewValue = [](int prev, int curr) { return 1; }}};

  tempResult.insert_or_assign(firstIndexInLine, mergeFeatures(firstPrevFeatures, firstAppliedFeatures));

  vector<Appliedfeature> secondAppliedFeatures{{.feature = {.name = "cv03", .value = 1}, .calcNewValue = [](int prev, int curr) { return 1; }}};

  auto firstNewFeatures = mergeFeatures(secondPrevFeatures, secondAppliedFeatures);

  tempResult.insert_or_assign(secondIndexInLine, firstNewFeatures);

  int fathaIndex = -1;

  if (firstIndexInLine + 1 < static_cast<int>(lineText.size()) &&
      lineText[firstIndexInLine + 1] == U'\u064E') {
    fathaIndex = firstIndexInLine + 1;
  } else if (
      firstIndexInLine + 2 < static_cast<int>(lineText.size()) &&
      lineText[firstIndexInLine + 1] == U'\u0651' &&
      lineText[firstIndexInLine + 2] == U'\u064E') {
    fathaIndex = firstIndexInLine + 2;
  }

  if (fathaIndex != -1) {
    int cv01Value = 0;
    auto ff = std::find_if(firstNewFeatures.begin(), firstNewFeatures.end(), [](const TextFontFeatures& x) { return x.name == "cv01"; });

    if (ff != firstNewFeatures.end()) {
      cv01Value = ff->value;
    }
    tempResult.insert_or_assign(fathaIndex, vector<TextFontFeatures>{{.name = "cv01", .value = static_cast<double>(1 + (int)floor(cv01Value / 3))}});
  }

  auto appliedResult = tryApplyFeatures(
      wordIndex,
      lineTextInfo,
      justInfo,
      tempResult);

  return appliedResult;
}

static bool applyKashidasSubWords(
    const LineTextInfo& lineTextInfo,
    JustInfo& justInfo,
    StretchType type,
    int nbLevels) {
  auto& wordInfos = lineTextInfo.wordInfos;
  vector<SubWordsMatch> matchresult;

  std::span<const Regex16> regExprs;
  switch (type) {
    case StretchType::Beh:
      regExprs = regexBeh;
      break;
    case StretchType::BehNonGreedy:
      regExprs = regexBehNonGreedy;
      type = StretchType::Beh;
      break;
    case StretchType::FinaAscendant:
      regExprs = justInfo.oldMadinah ? regexOldFinaAscendant : regexFinaAscendant;
      break;
    case StretchType::OtherKashidas:
      regExprs = regexOtherKashidas;
      break;
    case StretchType::Kaf:
      regExprs = regexKaf;
      break;
    case StretchType::SecondKashidaNotSameSubWord:
      regExprs = regexSecondKashidaNotSameSubWord;
      break;
    case StretchType::SecondKashidaSameSubWord:
      regExprs = regexSecondKashidaSameSubWord;
      break;
    case StretchType::None:
      return false;
  }

  for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
    matchresult.push_back(matchSubWords(wordInfos[wordIndex], regExprs));
  }

  for (int level = 1; level <= nbLevels; level++) {
    for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
      auto& subWordsMatch = matchresult[wordIndex];
      auto& wordLayout = justInfo.layoutResult[wordIndex];

      auto type1Applied = wordLayout.appliedKashidas.find(StretchType::Beh);
      auto type2Applied = wordLayout.appliedKashidas.find(StretchType::FinaAscendant);
      auto type3Applied = wordLayout.appliedKashidas.find(StretchType::OtherKashidas);
      auto type5Applied = wordLayout.appliedKashidas.find(StretchType::SecondKashidaNotSameSubWord);

      if (type == StretchType::Beh && (type2Applied != wordLayout.appliedKashidas.end() || type3Applied != wordLayout.appliedKashidas.end())) continue;
      if (type == StretchType::FinaAscendant && (type1Applied != wordLayout.appliedKashidas.end() || type3Applied != wordLayout.appliedKashidas.end()))
        continue;
      if (type == StretchType::OtherKashidas && (type1Applied != wordLayout.appliedKashidas.end() || type2Applied != wordLayout.appliedKashidas.end()))
        continue;

      auto done = false;

      for (
          int i = subWordsMatch.subWordIndexes.size() - 1;
          i >= 0 && !done;
          i--) {
        auto subWordIndex = subWordsMatch.subWordIndexes[i];

        for (auto match : subWordsMatch.matches[subWordIndex]) {
          auto firstSubWordMatchIndex = match.start("k1");

          if (firstSubWordMatchIndex == -1) continue;
          auto secondSubWordMacthIndex = firstSubWordMatchIndex + 1;

          if (type == StretchType::SecondKashidaNotSameSubWord) {
            auto type123 = type1Applied != wordLayout.appliedKashidas.end()   ? type1Applied
                           : type2Applied != wordLayout.appliedKashidas.end() ? type2Applied
                           : type3Applied != wordLayout.appliedKashidas.end() ? type3Applied
                                                                              : wordLayout.appliedKashidas.end();
            if (type123 != wordLayout.appliedKashidas.end() && type123->second.subWordIndex == subWordIndex) continue;
          } else if (type == StretchType::SecondKashidaSameSubWord) {
            auto type123 = type1Applied != wordLayout.appliedKashidas.end()   ? type1Applied
                           : type2Applied != wordLayout.appliedKashidas.end() ? type2Applied
                           : type3Applied != wordLayout.appliedKashidas.end() ? type3Applied
                                                                              : wordLayout.appliedKashidas.end();

            if (
                type123 != wordLayout.appliedKashidas.end() &&
                type123->second.subWordIndex == subWordIndex &&
                type123->second.characterIndexInSubWord == firstSubWordMatchIndex)
              continue;
            if (
                type5Applied != wordLayout.appliedKashidas.end() &&
                type5Applied->second.subWordIndex == subWordIndex &&
                type5Applied->second.characterIndexInSubWord == firstSubWordMatchIndex)
              continue;
          }

          AppliedResult appliedResult = AppliedResult::Forbiden;

          if (type == StretchType::Kaf) {
            appliedResult = applyKaf(lineTextInfo, justInfo, wordIndex, subWordIndex, firstSubWordMatchIndex, secondSubWordMacthIndex);
          } else {
            appliedResult = applyKashida(lineTextInfo, justInfo, wordIndex, subWordIndex, firstSubWordMatchIndex, secondSubWordMacthIndex);
          }

          if (appliedResult == AppliedResult::Positive) {
            wordLayout.appliedKashidas.insert_or_assign(type, SubWordCharIndex{subWordIndex, firstSubWordMatchIndex});
          } else if (appliedResult == AppliedResult::Overflow) {
            return true;
          } else if (appliedResult == AppliedResult::Forbiden) {
            continue;
          }

          done = true;

          break;
        }
      }
    }
  }
  return false;
}

static const Regex16 DecomRegExpr = makeRegex16(u"^(حم|لح).+$");

[[maybe_unused]] static bool applyDecomposition(
    const LineTextInfo& lineTextInfo,
    JustInfo& justInfo, const Regex16& regExpr,
    int nbLevels) {
  auto& wordInfos = lineTextInfo.wordInfos;

  for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
    const auto& wordInfo = wordInfos[wordIndex];
    for (int subWordIndex = 0; subWordIndex < static_cast<int>(wordInfo.subwords.size()); subWordIndex++) {
      const auto& subWord = wordInfo.subwords[subWordIndex];
      auto match = regExpr.match(subWord.baseText);
      if (!match.hasMatch()) continue;
      auto matchIndex = match.lastCapturedIndex();
      auto firstSubWordMatchIndex = match.start(matchIndex);
      auto secondSubWordMacthIndex = firstSubWordMatchIndex + 1;
      auto appliedResult = applyKashida(lineTextInfo, justInfo, wordIndex, subWordIndex, firstSubWordMatchIndex, secondSubWordMacthIndex);
      if (appliedResult == AppliedResult::Overflow) return true;
    }
  }
  return false;
}

static const TextString rightChars = dualJoinLetters;
static const TextString leftChars = dualJoinLetters + removeChars(rightNoJoinLetters, u"ء");
static const TextString rightKash = removeChars(rightChars, u"لك");
static const TextString leftKashidaFina = removeChars(leftChars, u"وهصضطظ");
static const TextString leftKashidaMedi = removeChars(leftKashidaFina, u"ه");
static const TextString jhk = u"جحخ";

static const TextString altFinPat = u"^.*([بتثفكنصضسشقيئى])$";
static const Regex16 altFinaPrio1Reg = makeRegex16(altFinPat);
static const TextString finalKashidaEndWord = formatPattern(u"^.*([%1][آاٱأإملهة])$", rightKash);
static const TextString finalKashida = formatPattern(u"^.*([%1][دذآاٱأإملهة])$", rightKash);
static const TextString hahKashida = formatPattern(u"^.*([%1][%2]).*$|^.*([%1][هة])$", jhk, leftKashidaMedi);
static const Regex16 regHahFinaAscenKashida = makeRegex16(hahKashida + u"|" + finalKashidaEndWord);
static const TextString behBehPat = u"^.+([بتثنيسشصض][بتثنيم]).+$";
static const TextString rehPat = formatPattern(u".*([%1][رز])", rightKash);
static const TextString otherPat = formatPattern(u".*([%1](?:[%2]|[%3]))", rightKash, mediLeftAsendant, leftKashidaMedi);
static const TextString kafPat = u"^.*([ك].).*$";
static const TextString patternAlt =
    altFinPat + u"|" + hahKashida + u"|" + finalKashida + u"|" + behBehPat + u"|" + rehPat + u"|" + otherPat + u"|" + kafPat;
static const Regex16 regExprAlt = makeRegex16(patternAlt);

static bool applySimpleJust(const LineTextInfo& lineTextInfo,
                            JustInfo& justInfo,
                            bool firstWordIncluded,
                            bool wordByWord,
                            int nbLevelAlt,
                            int nbLevelKashida) {
  auto& wordInfos = lineTextInfo.wordInfos;
  struct SubWordMatch {
    int subWordIndex;
    Regex16Match match;
    int type;
  };

  vector<SubWordMatch> matchresult;

  auto firstWordIndex = firstWordIncluded ? 0 : 1;

  for (int wordIndex = 0; wordIndex < static_cast<int>(wordInfos.size()); wordIndex++) {
    auto& wordInfo = wordInfos[wordIndex];
    SubWordMatch result{.subWordIndex = -1, .match = {}, .type = 0};
    if (wordInfo.baseText.empty() || wordIndex < firstWordIndex) {
      matchresult.push_back(result);
      continue;
    }

    auto lastIndex = wordInfo.subwords.size() - 1;
    auto& subWord = wordInfo.subwords[lastIndex];
    auto match = altFinaPrio1Reg.match(subWord.baseText);
    if (match.hasMatch()) {
      result.subWordIndex = lastIndex;
      result.match = match;
      result.type = 1;
    } else if (!contains(u"يئى", wordInfo.baseText.back())) {
      match = regHahFinaAscenKashida.match(subWord.baseText);
      if (match.hasMatch()) {
        result.subWordIndex = lastIndex;
        result.match = match;
        result.type = 2;
      } else {
        for (int subIndex = lastIndex; subIndex >= 0; subIndex--) {
          auto& subWord = wordInfo.subwords[subIndex];
          auto match = regExprAlt.match(subWord.baseText);
          if (match.hasMatch()) {
            result.subWordIndex = subIndex;
            result.match = match;
            result.type = 3;
            break;
          }
        }
      }
    }

    matchresult.push_back(result);
  }

  auto stretchedWords = std::map<int, bool>();

  for (int level = 1; level <= max(nbLevelAlt, nbLevelKashida); level++) {
    for (int wordIndex = wordInfos.size() - 1; wordIndex >= firstWordIndex; wordIndex--) {
      if (stretchedWords.find(wordIndex + 1) != stretchedWords.end()) continue;

      AppliedResult appliedResult = AppliedResult::NoChange;

      auto& wordInfo = wordInfos[wordIndex];
      auto& subWordsMatch = matchresult[wordIndex];

      auto& match = subWordsMatch.match;

      if (!match.hasMatch()) continue;

      auto subWordIndex = subWordsMatch.subWordIndex;

      auto matchIndex = match.lastCapturedIndex();

      if (subWordsMatch.type == 1 || (subWordsMatch.type == 3 && (matchIndex == 1))) {
        // Alternates
        if (level <= nbLevelAlt) {
          auto baseIndex = match.start(matchIndex);
          auto indexInLine = wordInfo.startIndex + wordInfo.subwords[subWordIndex].baseIndexes[baseIndex];
          appliedResult = applyAlternate(lineTextInfo, justInfo, wordIndex, indexInLine);
        }
      } else if (level <= nbLevelKashida) {
        auto firstSubWordMatchIndex = match.start(matchIndex);
        auto secondSubWordMacthIndex = firstSubWordMatchIndex + 1;

        if (matchIndex == 8 && subWordsMatch.type == 3) {
          // Kaf
          appliedResult = applyKaf(lineTextInfo, justInfo, wordIndex, subWordIndex, firstSubWordMatchIndex, secondSubWordMacthIndex);
        } else {
          // Kashidas
          appliedResult = applyKashida(lineTextInfo, justInfo, wordIndex, subWordIndex, firstSubWordMatchIndex, secondSubWordMacthIndex);
        }
      }

      if (appliedResult == AppliedResult::Overflow) {
        return true;
      } else if (appliedResult == AppliedResult::Positive) {
        if (wordByWord) {
          stretchedWords.insert({wordIndex, true});
        }
      }
    }
  }
  return false;
}

static void applyExperimentalJust(const LineTextInfo& lineTextInfo, JustInfo& justInfo) {
  applyKashidasSubWords(lineTextInfo, justInfo, StretchType::Beh, 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 3) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئ", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::Kaf, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::Beh, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئ", 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئبتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::Beh, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئبتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::SecondKashidaNotSameSubWord, 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::SecondKashidaSameSubWord, 2);
}
static void applyExperimental2Just(const LineTextInfo& lineTextInfo, JustInfo& justInfo) {
  applyKashidasSubWords(lineTextInfo, justInfo, StretchType::BehNonGreedy, 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::Kaf, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئ", 2) ||
      // applyDecomposition(lineTextInfo, justInfo, DecomRegExpr, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::BehNonGreedy, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئ", 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"بتثكن", 2) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئبتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::BehNonGreedy, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::FinaAscendant, 1) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::OtherKashidas, 1) ||
      applyAlternatesSubWords(lineTextInfo, justInfo, u"ىصضسشفقيئبتثكن", 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::SecondKashidaNotSameSubWord, 2) ||
      applyKashidasSubWords(lineTextInfo, justInfo, StretchType::SecondKashidaSameSubWord, 2);
}

constexpr int oldMargin = 320;
constexpr int fullMadinahWidth = 16700;
constexpr double maxSizeRatio = 1.05;

// These unencoded alternates are specific to the static riwayat font.
constexpr int alif = 11, shortAlif = 123, hamzaBelow = 52, kasra = 47;
constexpr int behInitial = 132, shortBeh = 133, flatMeem = 177, deepMeem = 180, kafBeforeLam = 248, shortKaf = 250;

static bool hasRiwayatForms(hb_font_t* font) {
  hb_codepoint_t meem;
  auto width = [&](int gid) { return hb_font_get_glyph_h_advance(font, gid); };
  return hb_font_get_nominal_glyph(font, u'م', &meem) && meem == 36 &&
         width(deepMeem) == 386 && width(flatMeem) == 550 &&
         width(behInitial) == 264 && width(shortBeh) == 145 &&
         width(kafBeforeLam) == 293 && width(shortKaf) == 155;
}

struct InkPoint { int x, y; };
using Outlines = map<int, vector<InkPoint>>;

static void sample(void* data, hb_draw_state_t* st, float a, float b, float c, float d, float x, float y) {
  auto& points = *static_cast<vector<InkPoint>*>(data);
  int steps = 1 + (std::abs(b - st->current_y) + std::abs(d - b) + std::abs(y - d)) / 9;
  for (int i = 0; i <= steps; ++i) {
    double t = double(i) / steps, u = 1 - t;
    auto at = [&](float p, float q, float r, float s) {
      return int(std::lround(u*u*u*p + 3*t*u*u*q + 3*t*t*u*r + t*t*t*s));
    };
    points.push_back({at(st->current_x, a, c, x), at(st->current_y, b, d, y)});
  }
}

static hb_draw_funcs_t* pen() {
  static auto funcs = [] {
    auto* f = hb_draw_funcs_create();
    hb_draw_funcs_set_line_to_func(f, [](hb_draw_funcs_t*, void* p, hb_draw_state_t* s, float x, float y, void*) {
      sample(p, s, s->current_x, s->current_y, x, y, x, y);
    }, nullptr, nullptr);
    hb_draw_funcs_set_cubic_to_func(f, [](hb_draw_funcs_t*, void* p, hb_draw_state_t* s, float a, float b, float c, float d, float x, float y, void*) {
      sample(p, s, a, b, c, d, x, y);
    }, nullptr, nullptr);
    hb_draw_funcs_make_immutable(f);
    return f;
  }();
  return funcs;
}

struct Profile {
  struct Band { int left = 1000000, right = -1000000; };
  std::array<Band, 150> bands;
  void add(int x, int y) {
    auto& b = bands[std::clamp((y + 1000) / 20, 0, 149)];
    b.left = min(b.left, x);
    b.right = max(b.right, x);
  }
  void merge(const Profile& p, int shift) {
    for (size_t i = 0; i < bands.size(); ++i) {
      bands[i].left = min(bands[i].left, p.bands[i].left + shift);
      bands[i].right = max(bands[i].right, p.bands[i].right + shift);
    }
  }
  int projection(const Profile& next) const {
    int left = 1000000, right = -1000000;
    for (size_t i = 0; i < bands.size(); ++i) {
      left = min(left, bands[i].left);
      right = max(right, next.bands[i].right);
    }
    if (left > 500000 || right < -500000) return 0;
    return right - left;
  }
  int atDistance(const Profile& next, int distance) const {
    int need = -1000000;
    for (int i = 0; i < int(bands.size()); ++i) {
      if (bands[i].left > bands[i].right) continue;
      int radius = distance / 20;
      for (int j = max(0, i - radius); j <= min(149, i + radius); ++j) {
        if (next.bands[j].left > next.bands[j].right) continue;
        int dy = std::abs(i - j) * 20;
        int x = next.bands[j].right - bands[i].left;
        if (x + distance > need)
          need = max(need, x + int(std::sqrt(distance * distance - dy * dy)));
      }
    }
    return need;
  }
  int maxSpace(const Profile& next) const {
    return min(projection(next), space(next) + 85);
  }
  int space(const Profile& next, int clear = 0, int guard = 0) const {
    int need = -1000000;
    for (int i = 0; i < 150; ++i) {
      if (bands[i].left > bands[i].right) continue;
      int radius = guard ? 3 : 0;
      for (int j = max(0, i - radius); j <= min(149, i + radius); ++j) {
        if (next.bands[j].left > next.bands[j].right) continue;
        int pad = std::abs(i - j) <= (clear > 90 ? 1 : 2) ? clear : guard;
        need = max(need, next.bands[j].right - bands[i].left + pad);
      }
    }
    return need;
  }
};

static int wordGap(TextView left, TextView right) {
  if (right.starts_with(u'۝')) return 210;
  if (left.starts_with(u'۝')) return 205;
  char16_t first = right.empty() ? 0 : spacingBase(right.front());
  char16_t last = 0;
  for (auto it = left.rbegin(); it != left.rend(); ++it) {
    auto ch = spacingBase(*it);
    if (contains(dualJoinLetters, ch) || contains(rightNoJoinLetters, ch)) {
      last = ch;
      break;
    }
  }
  bool hamza = contains(u"إأ", first) || (first == u'ا' && right.find_first_of(u"ٕٔ") <= 2);
  if (contains(u"اٱأإآ", last)) {
    if (hamza || first == u'ٱ') return 149;
    return contains(u"اٱأإآل", first) ? 160 : 126;
  }
  if (left.find_first_of(u"ۖۗۘۙۚۛۜ࣌") != TextView::npos) return 132;
  if (first == u'ك') return 99;
  if (hamza) return 105;
  if (contains(u"روز", last)) return 116;
  if (contains(u"اٱأإآ", first) || contains(u"كىي", last)) return 111;
  return 107;
}

static const vector<InkPoint>& outline(Outlines& outlines, hb_font_t* font, int gid) {
  auto [it, fresh] = outlines.try_emplace(gid);
  if (fresh) hb_font_draw_glyph(font, gid, pen(), &it->second);
  return it->second;
}

static void shortenJoins(LineLayoutInfo& line, const LineTextInfo& text, hb_font_t* font, Outlines& outlines, double pressure) {
  auto* table = hb_face_reference_table(hb_font_get_face(font), HB_TAG('D','K','s','j'));
  unsigned length;
  auto data = reinterpret_cast<const unsigned char*>(hb_blob_get_data(table, &length));
  auto number = [](const unsigned char* p) { return (p[0] << 8) | p[1]; };
  if (length < 4 || number(data) != 1 || length != 4u + 6u * number(data + 2)) {
    hb_blob_destroy(table);
    return;
  }
  int count = number(data + 2);
  auto record = [&](int i) { return data + 4 + 6*i; };
  struct Letter {
    int start;
    Profile ink;
    int room = 0;
  };
  auto& glyphs = line.glyphs;
  vector<Letter> word;
  for (int i = 0; i < int(glyphs.size()); ++i) {
    word.clear();
    int x = 0;
    for (; i < int(glyphs.size()); ++i) {
      const auto& g = glyphs[i];
      if (text.lineText[g.cluster] == u' ') break;
      x -= g.x_advance;
      if (g.x_advance || word.empty()) word.push_back({i, {}});
      for (auto p : outline(outlines, font, g.codepoint))
        word.back().ink.add(x + g.x_offset + p.x, g.y_offset + p.y);
    }
    for (int j = 1; j < int(word.size()); ++j) {
      const auto& prev = glyphs[word[j-1].start];
      const auto& next = glyphs[word[j].start];
      if (!contains(dualJoinLetters, text.lineText[prev.cluster])) continue;
      auto a = word[j-1].ink, b = word[j].ink;
      for (int k = 0; k < 150; ++k)
        if (k*20-1000 >= next.y_offset-20 && k*20-1000 <= next.y_offset+100)
          a.bands[k] = b.bands[k] = {};
      word[j].room = max(0, -a.space(b, 43, 32));
    }
    for (int j = 0; j < int(word.size()); ++j) {
      auto& g = glyphs[word[j].start];
      int lo = 0, hi = count;
      while (lo < hi) {
        int mid = (lo + hi)/2;
        if (number(record(mid)) < g.codepoint) lo = mid+1;
        else hi = mid;
      }
      int end = lo;
      while (end < count && number(record(end)) == g.codepoint) ++end;
      int left = j+1 < int(word.size()) ? word[j+1].room : 0;
      for (int n = lo + int(std::lround(pressure * (end-lo))); n > lo; --n) {
        auto p = record(n-1);
        int gid = number(p+2), cut = p[4]+p[5];
        if (p[4] > left || p[5] > word[j].room || cut >= g.x_advance) continue;
        if (hb_font_get_glyph_h_advance(font, gid) + cut != hb_font_get_glyph_h_advance(font, g.codepoint)) continue;
        // GPOS has already attached the marks relative to the old left edge.
        g.codepoint = gid;
        g.x_advance -= cut;
        if (j+1 < int(word.size())) word[j+1].room -= p[4];
        for (int k = word[j].start+1; k < i && !glyphs[k].x_advance; ++k) glyphs[k].x_offset -= p[4];
        break;
      }
    }
  }
  hb_blob_destroy(table);
}

// Estimate the book-sized marks' preferred positions before the page fitter
// sees their neighbours. The original outline still sets the collision floor.
static std::pair<int, int> bookMark(int gid, int y) {
  switch (gid) {
    case 42: return {3824, std::clamp(440 - y * 56 / 100, 45, 210)};
    case 43: return {3826, std::clamp(315 - y * 40 / 100, 30, 165)};
    case 44: return {3828, -55};
    case 45: return {3830, std::clamp(462 - y * 56 / 100, 45, 210)};
    case 46: return {3832, std::clamp(278 - y * 40 / 100, 30, 165)};
    case 47: return {3834, std::clamp((-312 - y) * 7 / 10, -70, 0)};
    case 48: return {3836, std::clamp(291 - y * 40 / 100, 30, 165)};
    case 49: return {3838, std::clamp(338 - y * 40 / 100, 30, 165)};
    case 50: return {3840, 45};
    case 87: return {3874, std::clamp(440 - y * 56 / 100, 45, 210)};
    case 88: return {3876, std::clamp(320 - y * 40 / 100, 30, 165)};
    case 89: return {3878, std::clamp((-312 - y) * 7 / 10, -70, 0)};
    case 102: return {3888, -48};
    case 103: return {3890, std::clamp(220 - y * 46 / 100, 0, 55)};
    case 104: return {3892, -70};
    default: return {gid, 0};
  }
}

static bool flatEnding(int gid) {
  return gid == flatMeem || (gid >= 1982 && gid <= 1993);
}

static double meemPreference(char16_t prior, double slack) {
  double loose = std::clamp(slack / 120., 0., 1.);
  switch (prior) {
    case u'ل': return 1.7 - 1.92 * loose;
    case u'ك': return .52 - 2.7 * loose;
    case u'ت': return -1.1 + 2.1 * loose;
    case u'ي': return -.55 + 2.0 * loose;
    default: return 0;
  }
}

static int insideGap(char16_t last, char16_t next, bool dagger, bool tight) {
  if (dagger) return tight ? 64 : 84;
  if (next == u'ك') return tight ? 58 : 80;
  if (contains(u"اأإآٱ", last)) {
    return tight ? 56 : 84;
  }
  if (contains(u"روزؤ", last)) {
    if (contains(u"روزؤ", next)) return tight ? 50 : 68;
    if (contains(u"اأإآٱ", next)) return tight ? 68 : 89;
    return contains(u"وؤ", last) ? (tight ? 66 : 95) : (tight ? 68 : 96);
  }
  return tight ? 58 : 75;
}

static void pack(LineLayoutInfo& line, const LineTextInfo& text, hb_font_t* font, Outlines& outlines, double pressure, vector<std::pair<int, int>>* limits = nullptr) {
  bool tight = pressure > 0;
  if (tight) shortenJoins(line, text, font, outlines, pressure);
  auto& glyphs = line.glyphs;
  Profile previous, previousBook, lastBody;
  bool book = hb_face_get_glyph_count(hb_font_get_face(font)) >= 3954 && hasRiwayatForms(font);
  int x = 0, space = -1, word = 0;
  bool tail = false, staggered = false;
  int priorGap = 0;
  for (int i = 0; i < int(glyphs.size());) {
    struct Part { int start, goal, strip; bool afterDagger, tail, tuck; Profile ink, fixed, fitted, body; };
    vector<Part> parts;
    char16_t last = 0;
    int cluster = 0;
    while (i < int(glyphs.size())) {
      auto& g = glyphs[i];
      auto ch = spacingBase(text.lineText[g.cluster]);
      if (ch == u' ') break;
      if (book && g.codepoint == 51 && i && glyphs[i-1].codepoint == 31 && i+2 < int(glyphs.size()) &&
          glyphs[i+1].codepoint == 46 && glyphs[i+2].codepoint == 211) {
        int lift = max(0, 220 + glyphs[i+2].y_offset - g.y_offset);
        g.y_offset += lift;
        glyphs[i+1].y_offset += lift;
      }
      const auto& info = text.wordInfos[word];
      if (book && g.codepoint == alif && !g.y_offset && i + 1 < int(glyphs.size())) {
        if (contains(u"ذد", last) && g.cluster == int(info.endIndex) && word + 1 < int(text.wordInfos.size()) &&
            !text.wordInfos[word + 1].text.empty() && contains(u"ٱال", text.wordInfos[word + 1].text.front())) {
          g.codepoint = shortAlif;
          g.y_offset = 165;
        } else if (contains(u"وؤ", last) && glyphs[i + 1].codepoint == hamzaBelow) {
          // Opens a path for the tail of the waw between the hamza and its kasra.
          g.y_offset = 15;
          glyphs[i + 1].y_offset += 38;
          if (i + 2 < int(glyphs.size()) && glyphs[i + 2].codepoint == kasra) glyphs[i + 2].y_offset -= 35;
        }
      }
      bool afterDagger = last == u'ٰ' && parts.size() > 1 && text.lineText[glyphs[parts.back().start].cluster] == u'ٰ';
      if (parts.empty() || (g.x_advance && (afterDagger || contains(rightNoJoinLetters, last)))) {
        bool dagger = ch == u'ٰ' || (last && TextView(text.lineText).substr(cluster, g.cluster - cluster).find(u'ٰ') != TextView::npos);
        int goal = insideGap(last, ch, dagger, tight);
        if (pressure < 0 && !contains(u"روزاأإآٱ", ch)) goal -= int(pressure * 15);
        int strip = contains(u"اأإآٱ", last) ? (tight ? 24 : 35) : 0;
        if (contains(u"ٱا", ch) && last == u'و' && g.cluster < int(text.wordInfos[word].endIndex)) goal = max(goal, 101);
        parts.push_back({i, goal, strip, afterDagger, contains(u"روزؤ", last), g.codepoint == alif && g.y_offset == 15, {}, {}, {}, {}});
      }
      if (g.x_advance) {
        last = ch;
        cluster = g.cluster;
      }
      x -= g.x_advance;
      auto [gid, dy] = book && !g.x_advance ? bookMark(g.codepoint, g.y_offset) : std::pair{g.codepoint, 0};
      for (auto p : outline(outlines, font, g.codepoint)) {
        parts.back().ink.add(x + g.x_offset + p.x, g.y_offset + p.y);
        if (g.x_advance && ch != u'ٰ') parts.back().body.add(x + g.x_offset + p.x, g.y_offset + p.y);
        if (g.x_advance || ch == last) parts.back().fixed.add(x + g.x_offset + p.x, g.y_offset + p.y);
      }
      for (auto p : outline(outlines, font, gid))
        parts.back().fitted.add(x + g.x_offset + p.x, g.y_offset + p.y + dy);
      ++i;
    }

    // A tail can reach past an alif to the dots of the following letter.
    int largest = 0, shift = 0;
    for (int j = int(parts.size()) - 1; j > 0; --j) {
      auto& a = parts[j - 1].ink;
      auto& b = parts[j].ink;
      int gap = -a.space(b);
      int move = 0;
      if (gap < 10000) {
        int bodies = -parts[j - 1].body.space(parts[j].body);
        move = bodies < 10000 ? bodies - parts[j].goal : 0;
        if (text.lineText[glyphs[parts[j].start].cluster] == u'ٰ')
          move = max(0, gap - (tight ? 46 : 84));
        if (parts[j].afterDagger) move = max(0, gap - 45);
        if (parts[j].tuck) move = min(move, 75);
        if (parts[j].strip) {
          // Preserve real tucks, e.g. the return below an interlocked lam-alif.
          int white = -parts[j - 1].body.projection(parts[j].body);
          if (bodies - white < 140) move = min(move, white - parts[j].strip);
        }
        if (parts[j].tail)
          move = min(move, -parts[j - 1].body.atDistance(parts[j].body, 51));
        for (int k = 0; k < j; ++k) {
          auto& ink = parts[k].ink;
          int limit = parts[j].tuck ? -ink.atDistance(b, 30) : parts[j].afterDagger ? -ink.space(b, 26, 22) : -ink.space(b, 38, 32);
          if (limit < 0) limit = min(0, -ink.space(b, 23));
          move = min(move, limit);
        }
        auto& advance = glyphs[parts[j].start].x_advance;
        if (move == advance) move = max(0, move - 1);
        advance -= move;
        x += move;
        int widest = largest;
        if (!parts[j].tuck && glyphs[parts[j].start].codepoint != shortAlif) {
          largest = max(largest, gap - move);
          int fixed = -parts[j - 1].fixed.space(parts[j].fixed) - move;
          if (fixed < 500) largest = max(largest, fixed - (tight ? 40 : 23));
          int opening = -parts[j - 1].fitted.space(parts[j].fitted) - move;
          if (opening < 500) largest = max(largest, min(opening - (tight ? 18 : 6), fixed));
          if (!tight && bodies < 250 && bodies - move - fixed > 20) largest = max(largest, bodies - move - 9);
          if (contains(u"رزو", text.lineText[glyphs[parts[j].start].cluster]))
            largest = max(largest, 102);
          // The white above a low tail is not an opening between letters.
          if (parts[j].tail || contains(u"رزو", text.lineText[glyphs[parts[j].start].cluster]))
            largest = max(widest, min(largest, tight ? 80 : 110));
        }
      }
      shift += move;
      a.merge(b, move);
      parts[j-1].fitted.merge(parts[j].fitted, move);
    }
    Profile current = parts.empty() ? Profile{} : parts.front().ink;
    Profile fitted = parts.empty() ? Profile{} : parts.front().fitted;
    if (space >= 0) {
      int clear = wordGap(text.wordInfos[word - 1].text, text.wordInfos[word].text);
      if (tail && clear < 200) clear = 98;
      if (staggered) clear = min(clear, 120);
      bool circle = clear > 200;
      if (tight && circle) clear -= int(95 * pressure);
      else if (tight && clear < 170) clear -= 13;
      clear = max(clear, max(largest, priorGap) + (tight ? 34 : 35));
      int need = previous.space(current, clear, 65);
      int inside = max(largest, priorGap);
      // Spare width may not consume the reserve for word contrast.
      int limit = circle ? 235 : 142;
      int origin = min(previous.maxSpace(current), previousBook.maxSpace(fitted));
      int cap = origin + limit;
      if (inside) need = max(need, previousBook.space(fitted, inside + (tight ? 30 : 45), 55));
      int ceiling = circle ? cap : previous.projection(current) + 208;
      auto& before = text.wordInfos[word - 1];
      auto& after = text.wordInfos[word];
      if (!circle && !before.baseText.empty() && !after.baseText.empty() && !parts.empty()) {
        int upper = wordCeiling(before.baseText.back(), after.baseText.front());
        int maxNear = lastBody.atDistance(parts.front().body, upper);
        if (maxNear > -10000) {
          int boundary = lastBody.atDistance(parts.front().body, std::clamp(inside + 20, 105, 150));
          need = max(need, boundary);
          cap = min(cap, maxNear);
          if (limits) {
            int visible = max(previous.space(current, inside + 19), previousBook.space(fitted, inside + 26, 55));
            maxNear += std::clamp(visible - maxNear, 0, 95);
          }
          ceiling = min(ceiling, maxNear);
        }
      }
      need = max(previous.space(current, 84, 65), min(ceiling, max(tight || tail ? -360 : -160, need)));
      glyphs[space].x_advance = need;
      if (limits) limits->emplace_back(max(0, cap - need), space);
    }
    lastBody = {};
    if (!parts.empty()) lastBody.merge(parts.back().body, shift);
    tail = false;
    staggered = !parts.empty() && glyphs[parts.back().start].codepoint == shortAlif;
    if (book && last == u'م') {
      for (int j = i - 1; j > space; --j)
        if (glyphs[j].x_advance) {
          tail = flatEnding(glyphs[j].codepoint);
          break;
        }
    }
    previous = current;
    previousBook = fitted;
    priorGap = largest;
    space = i++;
    ++word;
  }
  line.currentLineWidth = 0;
  for (const auto& g : glyphs) line.currentLineWidth += g.x_advance;
}

static void stretchLine(const LineTextInfo& lineTextInfo, JustInfo& justInfo, JustType justType) {
  if (justType == JustType::Madina) {
    applySimpleJust(lineTextInfo, justInfo, true, false, 2, 2);
  } else if (justType == JustType::IndoPak) {
    applySimpleJust(lineTextInfo, justInfo, false, true, 2, 2);
  } else if (justType == JustType::Experimental2) {
    applyExperimental2Just(lineTextInfo, justInfo);
  } else {
    applyExperimentalJust(lineTextInfo, justInfo);
  }
}

static JustResultByLine justifyLine(const LineTextInfo& lineTextInfo, hb_font_t* font, double fontSizeLineWidthRatio,
                                    double currentLineWidth, int spaceWidth,
                                    JustOption justOption,
                                    FeatureJustificationLayout& layout, bool oldMadinah) {
  auto desiredWidth = FONTSIZE / fontSizeLineWidthRatio;

  const auto& lineText = lineTextInfo.lineText;
  auto diff = desiredWidth - currentLineWidth;

  JustResultByLine result;

  result.xScale = 1;
  result.simpleSpacing = spaceWidth;
  result.ayaSpacing = spaceWidth;

  if (diff > 0) {
    const bool madinahBudgets = layout.useMadinahSpaceBudgets();
    const int standardBudget = std::max(250 - spaceWidth, 0);
    result.simpleStretchBudget = madinahBudgets ? std::min(100, spaceWidth) : standardBudget;
    result.ayaStretchBudget = madinahBudgets ? std::min(200, spaceWidth * 2) : standardBudget;
    const double spaceCapacity = result.simpleStretchBudget * lineTextInfo.simpleSpaceIndexes.size()
                               + result.ayaStretchBudget * lineTextInfo.ayaSpaceIndexes.size();
    const double spaceStretch = std::min(diff, spaceCapacity);
    currentLineWidth += spaceStretch;

    if (currentLineWidth < desiredWidth) {
      JustInfo justInfo{.desiredWidth = desiredWidth,
                        .textLineWidth = currentLineWidth,
                        .font = font,
                        .layout = &layout,
                        .catalog = layout.justificationCatalog(),
                        .oldMadinah = oldMadinah};
      if (layout.useLegacyWidthMeasurement()) {
        for (const auto& word : lineTextInfo.wordInfos)
          justInfo.layoutResult.push_back({getWidth(word.text, font, {}, &layout), {}});
      } else {
        justInfo.layoutResult.resize(lineTextInfo.wordInfos.size());
        justInfo.stretchWindows = runtime::stretchWindows(lineTextInfo.wordInfos);
      }
      stretchLine(lineTextInfo, justInfo, justOption.justType);
      result.fontFeatures = std::move(justInfo.fontFeatures);
    }

    result.minimumStretchSpacing = spaceWidth;
  } else {
    // shrink
    if (justOption.justStyle == JustStyle::SCLX) {
      float xScale = desiredWidth / currentLineWidth;
      auto ff = layout.createFont(font->x_scale / 1000, false);
      hb_font_set_variation(ff, HB_TAG('S', 'C', 'L', 'X'), xScale * 100);
      auto newCurrentLineWidth = getWidth(lineText, ff, {}, &layout);

      hb_font_destroy(ff);
      if (newCurrentLineWidth < currentLineWidth) {
        result.sclxAxis = xScale * 100;
        result.xScale = desiredWidth / newCurrentLineWidth;
      }

    } else {
      if (justOption.shrinkType == ShrinkType::Test) {
        for (int i = 0; i < runtime::kShrinkFeatureCount; i++) {
          result.globalFeatures.push_back({.name = shrinkFeatureName(i + 1), .value = 1});
        }

        result.preserveShapedSpaces = true;
      } else if (justOption.shrinkType == ShrinkType::Standard) {
        vector<hb_feature_t> features;
        vector<TextFontFeatures> prefix;

        // Only skip the measurements. Standard shrinking still preserves
        // shaped space advances and scales any remaining overflow below.
        const int limit = currentLineWidth > desiredWidth && runtime::hasShrinkFeatures(hb_font_get_face(font))
                              ? runtime::kShrinkFeatureCount : 0;
        int shrinkFeatureIndex = 1;
        while (currentLineWidth > desiredWidth && shrinkFeatureIndex <= limit) {
          auto featureName = shrinkFeatureName(shrinkFeatureIndex);
          prefix.push_back({featureName, 1});
          features.push_back({hb_tag_from_string(featureName.c_str(), static_cast<int>(featureName.size())),
                              (uint32_t)1,
                              (unsigned int)0,
                              (unsigned int)-1});
          auto newCurrentLineWidth = getWidth(lineText, font, features, &layout);
          if (newCurrentLineWidth < currentLineWidth) {
            currentLineWidth = newCurrentLineWidth;
            // Reuse the measured prefix. A zero-width step can still choose
            // the forms required by a subsequent contextual substitution.
            result.globalFeatures = prefix;
          }
          shrinkFeatureIndex++;
        }
        if (currentLineWidth < desiredWidth) {
          if (!lineTextInfo.spaces.empty())
            result.addedSpaceAfterShrink = (desiredWidth - currentLineWidth) / lineTextInfo.spaces.size();
          result.xScale = 1;
        } else {
          result.xScale = desiredWidth / currentLineWidth;
        }
        result.preserveShapedSpaces = true;
      } else {
        result.xScale = desiredWidth / currentLineWidth;
      }
    }
  }
  return result;
}

static JustResultByLine chooseStretch(const LineTextInfo& line, const LineLayoutInfo& natural, JustInfo& info, int room, double scale, int raw, bool refill = false, bool extraJoins = false) {
  JustResultByLine result{};
  if (room < 80) return result;
  struct Choice {
    int gain;
    double cost;
    map<int, vector<TextFontFeatures>> features;
  };
  const auto& words = line.wordInfos;
  vector<vector<Choice>> choices(words.size());
  vector<double> cumulative;
  double total = 0;
  info.layoutResult.resize(words.size());
  info.stretchWindows = stretchWindows(words);
  info.desiredWidth = room + 100;
  int strong = 0;
  for (const auto& word : words) {
    strong += word.baseText.ends_with(u'ن');
    for (size_t j = 1; j < word.baseText.size(); ++j) strong += word.baseText[j-1] == u'ك';
  }
  auto longKaf = [&](int i) {
    if (room <= 1900 || i < 0 || i >= int(words.size())) return false;
    auto kaf = words[i].baseText.find(u'ك');
    return kaf != TextString::npos && kaf + 1 < words[i].baseText.size();
  };
  const double R = std::clamp(raw / 1000., -1., 5.);
  const double prior = -6.9 + .96 * min(5., room / 1000.) - .84 * 16.7 * (1 / scale - 1) - .25 * strong;
  auto square = [](double x) { return x*x; };
  auto cost = [&](int gain, double score, int typical) {
    return gain < 450 ? .35 + square(gain / 520.) : -score + square((gain - typical) / 400.);
  };
  for (int i = 0; i < int(words.size()); ++i) {
    const auto& word = words[i];
    auto& options = choices[i];
    options.push_back({0, 0, {}});
    total += word.baseText.size();
    cumulative.push_back(total);
    if (word.baseText.empty()) continue;
    const auto& text = word.baseText;
    const int end = word.startIndex + word.baseIndexes.back();
    const double pos = double(i) / words.size();
    const double z = prior + .84 * pos;
    auto naturalGlyph = [&](int cluster) {
      for (const auto& g : natural.glyphs)
        if (g.cluster == cluster && g.x_advance) return int(g.codepoint);
      return 0;
    };
    int gid = naturalGlyph(end);
    auto trial = [&](double score, int typical, int levels, auto apply, int prefix = 0, double charge = 0.) {
      if (!prefix) {
        info.fontFeatures.clear();
        info.textLineWidth = 0;
        info.stretchWindows[i].acceptedWidth.reset();
      }
      bool large = false;
      for (int l = 0; l < levels; ++l) {
        if (apply(l) != AppliedResult::Positive) break;
        int gain = info.textLineWidth;
        if (gain - prefix < 60) break;
        large |= gain - prefix >= 450;
        double penalty = cost(gain - prefix, score, typical);
        if (typical == 830) {
          if (gid == 130) penalty = l ? penalty + 1.4 : raw > 150 ? -.55 : 1.5;
          else if (gid == 256 || gid == 258) penalty = -score + square((gain - prefix - 410) / 400.);
          else if (gid == 37 || gid == 181 || gid == 182)
            penalty = -score + square((gain - prefix - (gid == 181 ? 715 : 830)) / 400.);
        }
        if (gain - prefix >= 450 && gain - prefix > room * .52) break;
        int share = std::clamp(room * 2 / 5, 600, 1130);
        penalty += square(max(0, gain - prefix - share) / 255.);
        options.push_back({gain, charge + penalty, info.fontFeatures});
      }
      if (large && !prefix) total += 12 / (1 + std::exp(-score));
    };
    // The wide fatha has no room below a stacked maddah.
    bool canWiden = !TextView(line.lineText).substr(end + 1).starts_with(u"َٓ");
    bool noon = text.back() == u'ن';
    double bowl = z + (noon ? 2.09 + .25 : text.back() == u'ك' ? 2.25 : 1.38);
    if (text.ends_with(u"ين") || text.ends_with(u"ون")) bowl += .91;
    bool fatha = word.text.find(u'َ', word.baseIndexes.back()) != TextString::npos;
    if (fatha) bowl += 1.90;
    if (gid == 37)
      bowl = -4.39 + .96*R - .15*strong + .72*pos + 1.75*fatha + .97*text.ends_with(u"ون");
    else if (gid == 181)
      bowl = -4.38 + .77*R - .47*strong + 1.32*pos + 2.41*fatha;
    else if (gid == 182)
      bowl = -2.47 + .87*R - .22*strong + .11*pos + 1.01*fatha - .6;
    else if (gid == 256 || gid == 258)
      bowl = -2.75 + 1.07*R - .10*strong + 1.28*pos + .72*(i+1 == int(words.size())) - 1.1;
    else if (gid == 130)
      bowl = raw > 150 ? 1 : -1;
    if (noon && text.size() == 2 && (longKaf(i - 1) || longKaf(i + 1))) bowl -= 2;
    if (extraJoins && !fatha && contains(u"ىي", text.back())) bowl -= 4;
    auto widen = [&](int) { return applyAlternate(line, info, i, end); };
    if (canWiden && contains(u"بتثكنىيسشصضفق", text.back()))
      trial(bowl, 830, noon || refill ? 9 : 4, widen);
    for (int s = int(word.subwords.size()) - 1; s >= 0; --s) {
      const auto& part = word.subwords[s];
      auto kaf = part.baseText.find(u'ك');
      if (kaf != TextString::npos && kaf + 1 < part.baseText.size() &&
          (room > (refill ? 900 : 1900) || (room > 1230 && s && word.subwords[s-1].baseText.ends_with(u'ا')))) {
        auto marks = TextView(word.text).substr(part.baseIndexes[kaf] + 1, part.baseIndexes[kaf+1] - part.baseIndexes[kaf] - 1);
        if (marks.find(u"ـٔ") != TextView::npos ||
            (marks.find(u'ٰ') != TextView::npos && marks.find(u'ٓ') != TextView::npos)) continue;
        double score = z + .25 + 3.35 + (kaf == 0 ? 1.16 : .60);
        int form = naturalGlyph(word.startIndex + part.baseIndexes[kaf]);
        if (text.ends_with(u'م') && (flatEnding(gid) || text.find(u'ك') != text.rfind(u'ك'))) continue;
        if (form == 247 && s && word.subwords[s-1].baseText.ends_with(u'ا')) score += 3;
        if (kaf && part.baseText.find(u'ك', kaf + 1) >= part.baseText.size() - 1 &&
            (form == 252 || form == 254 || form == 255 || form == 257 || form == 696 || form == 697 || form == 699 || form == 702))
          score = -1.93 + 1.08*R - .43*strong;
        if (extraJoins) score += 6;
        auto start = [&] { return applyKaf(line, info, i, s, kaf, kaf + 1); };
        trial(score, 1100, text.back() == u'م' ? 1 : 5, [&](int level) {
          return level ? applyAlternate(line, info, i, word.startIndex + part.baseIndexes[kaf]) : start();
        });
        if (canWiden && noon && (extraJoins || word.startIndex + part.baseIndexes[kaf + 1] < end)) {
          info.fontFeatures.clear();
          info.textLineWidth = 0;
          info.stretchWindows[i].acceptedWidth.reset();
          if (start() == AppliedResult::Positive)
            trial(bowl, 830, 9, widen, info.textLineWidth, cost(info.textLineWidth, score, 1100));
        }
      }
      if (extraJoins) {
        for (int j = 0; j + 1 < int(part.baseText.size()); ++j) {
          if (part.baseText[j] == u'ك') continue;
          auto marks = TextView(word.text).substr(part.baseIndexes[j] + 1, part.baseIndexes[j+1] - part.baseIndexes[j] - 1);
          if (marks.find(u'ٓ') != TextView::npos || !contains(u"بتثنيجحخسشصضطظعغفقلم", part.baseText[j])) continue;
          double bonus = marks.find(u'ٰ') != TextView::npos ? 6 : 1;
          trial(z + bonus, 850, 6, [&](int) { return applyKashida(line, info, i, s, j, j+1); });
          if (!canWiden || !((noon && fatha) || text.back() == u'ت') || word.startIndex + part.baseIndexes[j+1] >= end) continue;
          info.fontFeatures.clear();
          info.textLineWidth = 0;
          info.stretchWindows[i].acceptedWidth.reset();
          for (int l = 0; l < 3 && applyKashida(line, info, i, s, j, j+1) == AppliedResult::Positive; ++l) {
            auto features = info.fontFeatures;
            int width = info.textLineWidth;
            auto window = info.stretchWindows[i].acceptedWidth;
            trial(bowl, 830, 9, widen, width, cost(width, z + bonus, 850));
            info.fontFeatures = features;
            info.textLineWidth = width;
            info.stretchWindows[i].acceptedWidth = window;
          }
        }
      }
      auto match = regExprAlt.match(part.baseText);
      if (!match.hasMatch() || match.lastCapturedIndex() == 1) continue;
      int j = match.start(match.lastCapturedIndex());
      if (part.baseText[j] == u'ك') continue;
      double score = z + (j ? .60 : 0) + 1.5 / (1 + .35 * strong);
      if (contains(u"جحخ", part.baseText[j])) score += 1.29;
      if (contains(u"الهةمدذ", part.baseText[j+1])) score += .93;
      trial(score, 600, refill ? 8 : 4, [&](int) {
        return applyKashida(line, info, i, s, j, j + 1);
      });
    }
    cumulative.back() = total;
  }

  // Keep the cheapest combination at each width, to a fraction of one cv01 step.
  struct State { double cost = 1e10; int width = 0, previous = 0, choice = 0, largest = 0; };
  vector<vector<State>> dp(words.size() + 1, vector<State>((room + 100) / 30 + 1));
  dp[0][0].cost = 0;
  for (size_t i = 0; i < words.size(); ++i) {
    double target = room * cumulative[i] / max(1., total);
    for (int k = 0; k < int(dp[i].size()); ++k) {
      auto& prev = dp[i][k];
      if (prev.cost == 1e10) continue;
      for (int j = 0; j < int(choices[i].size()); ++j) {
        auto& c = choices[i][j];
        int width = prev.width + c.gain;
        if (width > room + 100) continue;
        auto& next = dp[i + 1][width / 30];
        double value = prev.cost + c.cost + square((width - target) / 400);
        if (value < next.cost) next = {value, width, k, j, max(prev.largest, c.gain)};
      }
    }
  }
  double best = 1e10;
  int k = 0;
  for (int j = 0; j < int(dp.back().size()); ++j) {
    const auto& item = dp.back()[j];
    if (item.largest >= 450 && item.largest > .55 * item.width) continue;
    double error = (room - item.width) / (refill ? 45. : 130.);
    if (item.cost + error * error < best) {
      best = item.cost + error * error;
      k = j;
    }
  }
  for (int i = int(words.size()) - 1; i >= 0; --i) {
    const auto& state = dp[i + 1][k];
    const auto& c = choices[i][state.choice];
    result.fontFeatures.insert(c.features.begin(), c.features.end());
    k = state.previous;
  }
  return result;
}

// At the 1405 baseline pitch, a high stop can meet a descender on the row above.
struct MarkBox {
  double left, right, bottom, top;
  bool body = false;
};

static void clearTallMarks(LineLayoutInfo& line, hb_font_t* font, Outlines& outlines, vector<MarkBox>& above, int margin, LineLayoutInfo*& freeRow) {
  vector<MarkBox> below;
  double x = 0, size = line.fontSize;
  vector<std::pair<int, int>> forbidden;
  for (const auto& g : line.glyphs) {
    x -= g.x_advance;
    if (g.x_advance) {
      Profile tail;
      for (auto p : outline(outlines, font, g.codepoint)) {
        double y = (g.y_offset + p.y) * size;
        if (y < -300) tail.add(int((x + g.x_offset + p.x) * size), int(y));
      }
      for (int i = 0; i < 35; ++i) {
        auto& band = tail.bands[i];
        if (band.left <= band.right)
          below.push_back({double(band.left), double(band.right), double(i * 20 - 1000), 0, true});
      }
      continue;
    }
    if (g.y_offset > -350 && g.y_offset < 750) continue;
    hb_glyph_extents_t box;
    if (!hb_font_get_glyph_extents(font, g.codepoint, &box)) continue;
    double left = (x + g.x_offset + box.x_bearing) * size;
    double top = (g.y_offset + box.y_bearing) * size;
    MarkBox mark{left, left + box.width * size, top + box.height * size, top};
    if (mark.bottom < -350) below.push_back(mark);
    if (top < 950) continue;
    for (const auto& prev : above) {
      if (top + 40 < 1800 + prev.bottom) continue;
      double l = mark.left, r = mark.right;
      int pad = 45;
      if (prev.body) {
        l = 1e6;
        r = -1e6;
        pad = 15;
        for (auto p : outline(outlines, font, g.codepoint)) {
          if ((g.y_offset + p.y) * size + pad < 1800 + prev.bottom) continue;
          double px = (x + g.x_offset + p.x) * size;
          l = min(l, px);
          r = max(r, px);
        }
        if (l > r) continue;
      }
      int lo = int(std::floor((prev.left - r - pad) / size));
      int hi = int(std::ceil((prev.right - l + pad) / size));
      forbidden.emplace_back(lo, hi);
    }
  }
  std::sort(forbidden.begin(), forbidden.end());
  int left = 0, right = 0;
  for (auto [lo, hi] : forbidden)
    if (lo < right) right = max(right, hi);
  for (auto it = forbidden.rbegin(); it != forbidden.rend(); ++it)
    if (it->second > left) left = min(left, it->first);
  int shift = -left < right ? left : right;
  if (freeRow && std::abs(shift) > 200 && std::abs(shift) / 2 <= margin - 100) {
    int back = int(std::round((shift / 2 - shift) * size / freeRow->fontSize));
    if (std::abs(back) <= 200) {
      for (auto& g : freeRow->glyphs) g.x_offset += back;
      shift /= 2;
    }
  }
  bool clear = std::none_of(forbidden.begin(), forbidden.end(), [](auto range) {
    return range.first < 200 && range.second > -200;
  });
  freeRow = clear && margin >= 300 ? &line : nullptr;
  if (shift && std::abs(shift) <= margin - 100) {
    for (auto& g : line.glyphs) g.x_offset += shift;
    for (auto& mark : below) {
      mark.left += shift * size;
      mark.right += shift * size;
    }
  }
  above = std::move(below);
}

static bool fillsMargins(const LineToJustify& line, double emScale) {
  return line.lineJustification == LineJustification::Distribute && line.width >= fullMadinahWidth * emScale;
}

// How far the letters stop short of each end of the line's advance width.
static std::pair<int, int> sideBearings(const LineLayoutInfo& line, hb_font_t* font, Outlines& outlines) {
  int x = 0, left = INT_MAX, right = INT_MIN;
  for (const auto& g : line.glyphs) {
    x -= g.x_advance;
    if (!g.x_advance) continue;
    for (auto p : outline(outlines, font, g.codepoint)) {
      left = min(left, x + g.x_offset + p.x);
      right = max(right, x + g.x_offset + p.x);
    }
  }
  return left > right ? std::pair{0, 0} : std::pair{left - x, -right};
}

static void spaceOldMadinah(vector<LineLayoutInfo>& page, hb_font_t* font, Outlines& outlines,
                            vector<vector<std::pair<int, int>>>& limits, const vector<LineToJustify>& lines, double emScale) {
  vector<MarkBox> above;
  LineLayoutInfo* freeRow = nullptr;
  double scale = 1;
  auto fitted = [&](const LineLayoutInfo& line) {
    auto [left, right] = sideBearings(line, font, outlines);
    return (line.desiredLineWidth - 2. * oldMargin * emScale) / max(1, line.currentLineWidth - left - right);
  };
  for (const auto& line : page) {
    if (line.type != LineType::Line || !line.desiredLineWidth) continue;
    scale = std::min(scale, line.fontSize);
    if (line.currentLineWidth > 0) scale = std::min(scale, fitted(line));
  }
  for (size_t row = 0; row < page.size(); ++row) {
    auto& line = page[row];
    if (line.type != LineType::Line || !line.desiredLineWidth) {
      above.clear();
      continue;
    }
    line.fontSize = min({line.fontSize, scale * maxSizeRatio, fitted(line)});
    auto& spaces = limits[row];
    int remaining = spaces.size();
    if (remaining) {
      int target = std::lround(line.desiredLineWidth / line.fontSize);
      int spare = target - line.currentLineWidth;
      auto [left, right] = sideBearings(line, font, outlines);
      int inset = std::lround(oldMargin * emScale / line.fontSize);
      int margin = inset - left, rightMargin = inset - right;
      spare -= margin + rightMargin;
      auto& glyphs = line.glyphs;
      std::sort(spaces.begin(), spaces.end());
      for (auto [room, index] : spaces) {
        int extra = min(room, spare / remaining--);
        glyphs[index].x_advance += extra;
        spare -= extra;
      }
      if (spare && fillsMargins(lines[row], emScale) && spaces.size() > 1) {
        remaining = spaces.size();
        for (auto [room, index] : spaces) {
          int extra = spare / remaining--;
          glyphs[index].x_advance += extra;
          spare -= extra;
        }
      }
      rightMargin += spare / 2;
      margin += spare - spare / 2;
      for (auto& g : glyphs) {
        if (g.x_advance) {
          g.x_advance += rightMargin;
          break;
        }
        g.x_offset -= rightMargin;
      }
      for (auto it = glyphs.rbegin(); it != glyphs.rend(); ++it) {
        it->x_offset += margin;
        if (it->x_advance) {
          it->x_advance += margin;
          break;
        }
      }
      line.currentLineWidth = target;
      if (row && page[row - 1].desiredLineWidth != line.desiredLineWidth) above.clear();
      clearTallMarks(line, font, outlines, above, margin, freeRow);
    } else {
      above.clear();
    }
    line.overfull = line.renderedOverflow();
  }
}

}  // namespace

std::vector<LineLayoutInfo> FeatureJustifier::justifyPage(
    double emScale, int pageWidth, const std::vector<LineToJustify>& lines,
    bool newFace, bool tajweedColor,
    hb_buffer_cluster_level_t clusterLevel, JustOption justOption,
    const std::string& mushafLayout) const {
  vector<LineLayoutInfo> page;

  hb_font_t* justifyFont = layout_.createFont(1, newFace);

  int spaceWidth = getWidth(u" ", justifyFont, {}, &layout_);

  auto minRatio = 1000.0;
  auto maxRatio = 0.00000001;

  digitalkhatt::PageTajweedResult tajweedResults(lines.size());

  if (tajweedColor) {
    // The patterns are fixed. Each thread needs its own PCRE2 match data.
    thread_local digitalkhatt::tajweed::TajweedService tajweedService;
    tajweedResults = tajweedService.applyTajweedByPage(lines, mushafLayout.find("indopak") != std::string::npos);
  }

  const bool oldMadinah = mushafLayout == "oldmadinah";
  const bool oldSpacing = oldMadinah && layout_.useMadinahSpaceBudgets() && justOption.justStyle == JustStyle::SameSizeByPage;
  Outlines outlines;
  vector<LineLayoutInfo> naturalLines(oldSpacing ? lines.size() : 0);
  vector<JustResultByLine> settings(naturalLines.size());
  vector<double> pressure(naturalLines.size()), slack(naturalLines.size());
  vector<vector<std::pair<int, int>>> limits(naturalLines.size());
  vector<double> naturalWidths;
  naturalWidths.reserve(lines.size());
  const bool fitPage = justOption.justStyle == JustStyle::SameSizeByPage || justOption.justStyle == JustStyle::FontSizeXScale;
  for (const auto& line : lines) {
    const bool needsWidth = line.lineType == LineType::Line || (fitPage && line.width != 0);
    const bool fitLine = fitPage && line.width != 0;
    double naturalWidth = 0;
    if (needsWidth) {
      if (oldSpacing && line.lineType == LineType::Line && line.width) {
        auto text = analyzeLineForJust(line.text);
        int y = 0;
        auto& setup = settings[naturalWidths.size()];
        auto& squeeze = pressure[naturalWidths.size()];
        auto measure = [&] {
          auto result = shapeLine(layout_, line.width, text, setup, false, 1, justifyFont,
                                  y, tajweedResults[naturalWidths.size()]);
          if (!squeeze) {
            int spaces = int(text.spaces.size()) * spaceWidth;
            slack[naturalWidths.size()] = (line.width - result.currentLineWidth - spaces) / double(text.wordInfos.size());
          }
          pack(result, text, justifyFont, outlines, squeeze);
          return result;
        };
        auto& base = naturalLines[naturalWidths.size()];
        base = measure();
        if (slack[naturalWidths.size()] < 200) {
          // cv19 matches both bases and the intervening sukun, not just the two letters.
          for (int j = 0; j + 2 < int(line.text.size()); ++j) {
            if (contains(u"صض", line.text[j]) && contains(u"ْۡ", line.text[j + 1]) && contains(u"جحخ", line.text[j + 2])) {
              for (int k = j; k <= j + 2; ++k)
                setup.fontFeatures[k].push_back({.name = "cv19", .value = 1});
            }
          }
          if (!setup.fontFeatures.empty()) base = measure();
        }
        if (base.currentLineWidth + 1100 < line.width) {
          squeeze = max(-1., (base.currentLineWidth + 1100 - line.width) / 1600.);
          base = measure();
        }
        if (base.currentLineWidth > line.width) {
          squeeze = min(1., (base.currentLineWidth - line.width) / 1200.);
          base = measure();
          if (base.currentLineWidth > line.width && hasRiwayatForms(justifyFont)) {
            for (const auto& g : base.glyphs) {
              if (g.cluster && text.lineText[g.cluster - 1] != u' ') continue;
              auto start = TextView(text.lineText).substr(g.cluster, 6);
              if (g.codepoint == behInitial && start.size() > 1 && start[0] != u'ب' && start[1] == u'َ') setup.substitutions[g.cluster] = shortBeh;
              if (g.codepoint == kafBeforeLam && start.size() > 2 && contains(u"لا", start[2]) &&
                  start.find_first_of(u"ٕٔٓ") == TextView::npos) setup.substitutions[g.cluster] = shortKaf;
            }
            auto compact = measure();
            if (compact.currentLineWidth < base.currentLineWidth) base = std::move(compact);
            else setup.substitutions.clear();
          }
          setup.preserveShapedSpaces = true;
        }
        naturalWidth = base.currentLineWidth;
      } else if (oldMadinah) {
        // The static 1405 font needs mark positioning in stretch decisions too.
        runtime::ShapingBuffer positioned{runtime::shape(line.text, justifyFont, {}, &layout_, {}, false)};
        naturalWidth = runtime::getBufferWidth(positioned.get());
      } else {
        naturalWidth = getWidth(line.text, justifyFont, {}, &layout_);
      }
    }
    naturalWidths.push_back(naturalWidth);
    if (!fitLine) continue;
    const double fontSizeLineWidthRatio = FONTSIZE * emScale / line.width;
    const double ratio = (FONTSIZE / fontSizeLineWidthRatio) / naturalWidth;
    minRatio = min(ratio, minRatio);
    maxRatio = max(ratio, maxRatio);
  }

  int currentyPos = layout_.topSpace() << layout_.scaleBy();

  double fontRatio;

  if (justOption.justStyle == JustStyle::SameSizeByPage) {
    fontRatio = std::min(minRatio * (oldSpacing ? maxSizeRatio : 1), 1.0);
  } else if (justOption.justStyle == JustStyle::FontSizeXScale) {
    double maxThresholdRatio = 1.2;
    double minThresholdRatio = 0.95;
    double maxStretchRatio = 0.02;
    double maxShrinkRatio = 0.02;
    if (maxRatio > maxThresholdRatio && minRatio < minThresholdRatio) {
      // very inconsistent, keep font size
      fontRatio = 1;
    } else if (maxRatio <= maxThresholdRatio && minRatio >= minThresholdRatio) {
      // within tolerance threshold, keep font size
      fontRatio = 1;
    } else if (maxRatio > maxThresholdRatio) {
      double diff = std::min(maxRatio - maxThresholdRatio, maxStretchRatio);
      diff = std::min(diff, minRatio - minThresholdRatio);
      fontRatio = 1 + diff;
    } else {
      double diff = std::min(minThresholdRatio - minRatio, maxShrinkRatio);
      diff = std::min(diff, maxThresholdRatio - maxRatio);
      fontRatio = 1 - diff;
    }
  } else {
    fontRatio = 1;
  }

  if (fontRatio != 1) fontRatio = layout_.effectiveFontScale(emScale * fontRatio) / emScale;

  for (auto lineIdx = 0; lineIdx < static_cast<int>(lines.size()); lineIdx++) {
    auto& line = lines[lineIdx];

    auto lineTextInfo = analyzeLineForJust(line.text);

    auto fontSizeLineWidthRatio = line.width != 0 ? (double)FONTSIZE * emScale / line.width : 1;

    JustResultByLine justResultByLine;

    if (line.lineType == LineType::Bism) {
      justResultByLine.globalFeatures.push_back({line.basm2 ? "bism" : "basm", 1});
      justResultByLine.ayaSpacing = spaceWidth;
      justResultByLine.simpleSpacing = spaceWidth;
      justResultByLine.xScale = 1;
    } else if (line.lineType == LineType::Sura) {
      justResultByLine.ayaSpacing = spaceWidth;
      justResultByLine.simpleSpacing = spaceWidth;
      justResultByLine.xScale = 1;
    } else if (oldSpacing && line.width) {
      justResultByLine = settings[lineIdx];
      int room = std::min(24000., line.width / (fontRatio * emScale) - naturalWidths[lineIdx] - 2 * oldMargin);
      if (justResultByLine.preserveShapedSpaces && room > 0) {
        int y = currentyPos;
        JustResultByLine normalPlan;
        normalPlan.fontFeatures = settings[lineIdx].fontFeatures;
        auto normal = shapeLine(layout_, line.width, lineTextInfo, normalPlan, false, 1, justifyFont,
                                y, tajweedResults[lineIdx]);
        pack(normal, lineTextInfo, justifyFont, outlines, 0);
        if (normal.currentLineWidth + 2 * oldMargin <= line.width / (fontRatio * emScale)) {
          room = std::min(24000., line.width / (fontRatio * emScale) - normal.currentLineWidth - 2 * oldMargin);
          pressure[lineIdx] = 0;
          naturalLines[lineIdx] = std::move(normal);
          justResultByLine = std::move(normalPlan);
        }
      }
      if (!justResultByLine.preserveShapedSpaces && room > 0) {
        JustInfo info{.font = justifyFont, .layout = &layout_, .oldMadinah = true};
        int raw = line.width / emScale - naturalWidths[lineIdx] - 2 * oldMargin;
        justResultByLine = chooseStretch(lineTextInfo, naturalLines[lineIdx], info, room, fontRatio, raw);
        for (const auto& [j, features] : settings[lineIdx].fontFeatures)
          justResultByLine.fontFeatures[j].push_back(features.front());
      }
    } else {
      justResultByLine = justifyLine(lineTextInfo, justifyFont, fontSizeLineWidthRatio * fontRatio, naturalWidths[lineIdx], spaceWidth, justOption, layout_, oldMadinah);
    }

    hb_font_t* shapeFont = justifyFont;
    auto lineFontScale = emScale;
    auto newFont = false;
    if (fontRatio != 1) {
      lineFontScale = emScale * fontRatio;
    } else if (justOption.justStyle == JustStyle::FontSize && justResultByLine.xScale != 1) {
      lineFontScale = emScale * justResultByLine.xScale;
      justResultByLine.xScale = 1;
    }
    if (justResultByLine.sclxAxis != 0) {
      newFont = true;
      shapeFont = layout_.createFont(1, false);
      hb_font_set_variation(shapeFont, HB_TAG('S', 'C', 'L', 'X'), justResultByLine.sclxAxis);
    }

    auto lineLayoutInfo = shapeLine(layout_, line.width, lineTextInfo, justResultByLine, tajweedColor, lineFontScale, shapeFont, currentyPos, tajweedResults[lineIdx]);
    // Historical replay centers before applying the legacy output transform.
    if (line.lineJustification == LineJustification::Center)
      lineLayoutInfo.xstartposition = static_cast<int>((pageWidth - lineLayoutInfo.renderedWidth()) / 2);
    lineLayoutInfo.type = line.lineType;
    if (oldSpacing && line.lineType == LineType::Line && line.width) {
      auto& spaces = limits[lineIdx];
      auto fit = [&](LineLayoutInfo& shaped, JustResultByLine& plan, auto& gaps) {
        auto& words = lineTextInfo.wordInfos;
        map<int, int> alternates;
        double preference = 0;
        if (hasRiwayatForms(shapeFont)) {
          for (const auto& word : words) {
            const auto& bases = word.baseText;
            if (bases.size() < 2 || bases.back() != u'م') continue;
            double flat = meemPreference(bases[bases.size()-2], slack[lineIdx]);
            bool bar = false;
            for (const auto& g : shaped.glyphs) {
              if (g.cluster < word.startIndex || g.cluster > word.endIndex) continue;
              if (line.text[g.cluster] == u'ك' && g.x_advance > 1000) bar = true;
            }
            if (bar) flat = -2;
            else if (!flat || word.text.find_first_of(u"ٌࣱٍࣲِ", word.baseIndexes.back()) != TextString::npos) continue;
            int end = word.startIndex + word.baseIndexes.back();
            for (auto& g : shaped.glyphs) {
              if (g.cluster != end || !g.x_advance) continue;
              int gid = g.codepoint;
              if (flat > 0 && (gid == deepMeem || (gid >= 1994 && gid <= 2005)))
                alternates[end] = gid == deepMeem ? flatMeem : gid - 12;
              if (flat < 0 && flatEnding(gid))
                alternates[end] = gid == flatMeem ? deepMeem : gid + 12;
              if (alternates.contains(end)) preference += std::abs(flat);
            }
          }
        }
        pack(shaped, lineTextInfo, shapeFont, outlines, pressure[lineIdx], &gaps);
        if (!alternates.empty()) {
          for (auto [cluster, gid] : alternates) plan.substitutions[cluster] = gid;
          int y = shaped.ystartposition;
          auto other = shapeLine(layout_, line.width, lineTextInfo, plan, tajweedColor,
                                 lineFontScale, shapeFont, y, tajweedResults[lineIdx]);
          vector<std::pair<int, int>> room;
          pack(other, lineTextInfo, shapeFont, outlines, pressure[lineIdx], &room);
          int target = int(line.width / lineFontScale) - 2 * oldMargin;
          int extra = other.currentLineWidth - max(target, shaped.currentLineWidth);
          if (extra <= min(380, int(320 * preference))) {
            other.type = line.lineType;
            shaped = std::move(other);
            gaps = std::move(room);
          }
        }
      };
      fit(lineLayoutInfo, justResultByLine, spaces);
      if (fillsMargins(line, emScale) && spaces.size() > 1) {
        int target = std::lround(line.width / lineFontScale) - 2 * oldMargin;
        auto deficit = [&](const LineLayoutInfo& shaped, const auto& gaps) {
          int remaining = target - shaped.currentLineWidth;
          for (auto [capacity, index] : gaps) remaining -= capacity;
          return remaining;
        };
        int missing = deficit(lineLayoutInfo, spaces);
        for (bool extraJoins : {false,true}) {
          // Reserve one extension step for the difference between nominal and packed gains.
          if (justResultByLine.preserveShapedSpaces || missing <= (extraJoins ? 120 : 0)) break;
          int raw = int(line.width / emScale) - naturalWidths[lineIdx] - 2 * oldMargin;
          int room = std::min(24000, int(target - naturalWidths[lineIdx]) + (extraJoins ? -120 : missing));
          JustInfo info{.font = justifyFont, .layout = &layout_, .oldMadinah = true};
          auto plan = chooseStretch(lineTextInfo, naturalLines[lineIdx], info, room, fontRatio, raw, true, extraJoins);
          for (const auto& [j, features] : settings[lineIdx].fontFeatures)
            plan.fontFeatures[j].push_back(features.front());
          int y = lineLayoutInfo.ystartposition;
          auto wider = shapeLine(layout_, line.width, lineTextInfo, plan, tajweedColor,
                                 lineFontScale, shapeFont, y, tajweedResults[lineIdx]);
          wider.type = line.lineType;
          vector<std::pair<int, int>> gaps;
          fit(wider, plan, gaps);
          if (wider.currentLineWidth <= target && wider.currentLineWidth > lineLayoutInfo.currentLineWidth &&
              deficit(wider, gaps) < missing) {
            missing = deficit(wider, gaps);
            lineLayoutInfo = std::move(wider);
            spaces = std::move(gaps);
          }
        }
      }
    }

    if (newFont) {
      hb_font_destroy(shapeFont);
    }
    if (justOption.justStyle == JustStyle::SCLX) {
      lineLayoutInfo.fontSize = lineLayoutInfo.fontSize * justResultByLine.xScale;
      lineLayoutInfo.xscale = 1;
      layout_.setLineParameter(lineLayoutInfo, ScaleXAxis, static_cast<double>(justResultByLine.sclxAxis));
    } else if (lineLayoutInfo.type == LineType::Line) {
      if (justOption.justStyle == JustStyle::XScale) {
        lineLayoutInfo.xscale = justResultByLine.xScale;
      } else {
        lineLayoutInfo.xscale = 1;
      }
    }

    lineLayoutInfo.overfull = lineLayoutInfo.renderedOverflow();
    page.push_back(lineLayoutInfo);
  }

  if (oldSpacing) spaceOldMadinah(page, justifyFont, outlines, limits, lines, emScale);
  if (oldMadinah && hasRiwayatForms(justifyFont)) fitOldMadinahMarks(page, justifyFont);

  hb_font_destroy(justifyFont);

  return page;
}

}  // namespace digitalkhatt::justify
