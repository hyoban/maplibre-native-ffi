#include <cstdint>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <mln/text/bidi.hpp>
#include <mln/util/i18n.hpp>
#include <mln/util/platform.hpp>
#include <mln/util/utf.hpp>

#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>

#include "platform/android/java_vm.hpp"

namespace {

using UChar = char16_t;
using UChar32 = int32_t;
using UErrorCode = int32_t;
using UBiDiLevel = uint8_t;
struct UBiDi;

constexpr UErrorCode kUZeroError = 0;
constexpr UErrorCode kUBufferOverflowError = 15;
constexpr UBiDiLevel kUBiDiDefaultLtr = 0xfe;
constexpr int32_t kUBiDiRtl = 1;
constexpr uint16_t kUBiDiDoMirroring = 2;
constexpr uint16_t kUBiDiRemoveBidiControls = 8;

struct AndroidIcuApi {
  UBiDi* (*ubidi_open)();
  void (*ubidi_close)(UBiDi*);
  int32_t (*ubidi_countParagraphs)(UBiDi*);
  void (*ubidi_getParagraphByIndex)(
    const UBiDi*, int32_t, int32_t*, int32_t*, UBiDiLevel*, UErrorCode*
  );
  void (*ubidi_setPara)(
    UBiDi*, const UChar*, int32_t, UBiDiLevel, UBiDiLevel*, UErrorCode*
  );
  void (*ubidi_setLine)(const UBiDi*, int32_t, int32_t, UBiDi*, UErrorCode*);
  int32_t (*ubidi_countRuns)(UBiDi*, UErrorCode*);
  int32_t (*ubidi_getVisualRun)(UBiDi*, int32_t, int32_t*, int32_t*);
  int32_t (*ubidi_writeReverse)(
    const UChar*, int32_t, UChar*, int32_t, uint16_t, UErrorCode*
  );
  int32_t (*ubidi_writeReordered)(
    UBiDi*, UChar*, int32_t, uint16_t, UErrorCode*
  );
  int32_t (*ubidi_getProcessedLength)(const UBiDi*);
  int32_t (*u_charDirection)(UChar32);
  int8_t (*u_charType)(UChar32);
  const char* (*u_errorName)(UErrorCode);
  UChar* (*u_strFromUTF8)(
    UChar*, int32_t, int32_t*, const char*, int32_t, UErrorCode*
  );
  char* (*u_strToUTF8)(
    char*, int32_t, int32_t*, const UChar*, int32_t, UErrorCode*
  );
  int32_t (*u_strToUpper)(
    UChar*, int32_t, const UChar*, int32_t, const char*, UErrorCode*
  );
  int32_t (*u_strToLower)(
    UChar*, int32_t, const UChar*, int32_t, const char*, UErrorCode*
  );
  bool ready;
};

pthread_once_t g_icu_once = PTHREAD_ONCE_INIT;
AndroidIcuApi g_icu{};

template <typename Fn>
auto load_sym(void* handle, const char* name, Fn& out) -> bool {
  out = reinterpret_cast<Fn>(dlsym(handle, name));
  return out != nullptr;
}

void init_android_icu() {
  void* lib = dlopen("libicu.so", RTLD_LAZY | RTLD_LOCAL);
  if (lib == nullptr) return;
  g_icu.ready =
    load_sym(lib, "ubidi_open", g_icu.ubidi_open) &&
    load_sym(lib, "ubidi_close", g_icu.ubidi_close) &&
    load_sym(lib, "ubidi_countParagraphs", g_icu.ubidi_countParagraphs) &&
    load_sym(
      lib, "ubidi_getParagraphByIndex", g_icu.ubidi_getParagraphByIndex
    ) &&
    load_sym(lib, "ubidi_setPara", g_icu.ubidi_setPara) &&
    load_sym(lib, "ubidi_setLine", g_icu.ubidi_setLine) &&
    load_sym(lib, "ubidi_countRuns", g_icu.ubidi_countRuns) &&
    load_sym(lib, "ubidi_getVisualRun", g_icu.ubidi_getVisualRun) &&
    load_sym(lib, "ubidi_writeReverse", g_icu.ubidi_writeReverse) &&
    load_sym(lib, "ubidi_writeReordered", g_icu.ubidi_writeReordered) &&
    load_sym(lib, "ubidi_getProcessedLength", g_icu.ubidi_getProcessedLength) &&
    load_sym(lib, "u_charDirection", g_icu.u_charDirection) &&
    load_sym(lib, "u_charType", g_icu.u_charType) &&
    load_sym(lib, "u_errorName", g_icu.u_errorName) &&
    load_sym(lib, "u_strFromUTF8", g_icu.u_strFromUTF8) &&
    load_sym(lib, "u_strToUTF8", g_icu.u_strToUTF8) &&
    load_sym(lib, "u_strToUpper", g_icu.u_strToUpper) &&
    load_sym(lib, "u_strToLower", g_icu.u_strToLower);
}

auto icu() -> const AndroidIcuApi& {
  pthread_once(&g_icu_once, init_android_icu);
  return g_icu;
}

auto u_failed(UErrorCode code) -> bool { return code > kUZeroError; }

auto error_name(UErrorCode code) -> const char* {
  const auto& api = icu();
  return api.u_errorName != nullptr ? api.u_errorName(code) : "ICU error";
}

auto transform_case_utf8(const std::string& str, bool upper) -> std::string {
  if (str.empty()) return str;
  bool ascii_only = true;
  for (unsigned char c : str) {
    if (c >= 0x80U) {
      ascii_only = false;
      break;
    }
  }
  if (ascii_only) {
    std::string out = str;
    for (char& ch : out) {
      if (upper && ch >= 'a' && ch <= 'z')
        ch = static_cast<char>(ch - 'a' + 'A');
      else if (!upper && ch >= 'A' && ch <= 'Z')
        ch = static_cast<char>(ch - 'A' + 'a');
    }
    return out;
  }

  const auto& api = icu();
  if (!api.ready) return str;

  UErrorCode err = kUZeroError;
  int32_t u16_len = 0;
  api.u_strFromUTF8(
    nullptr, 0, &u16_len, str.data(), static_cast<int32_t>(str.size()), &err
  );
  if (err != kUBufferOverflowError && u_failed(err)) return str;

  std::u16string u16(static_cast<std::size_t>(u16_len), u'\0');
  err = kUZeroError;
  api.u_strFromUTF8(
    u16.data(), u16_len, &u16_len, str.data(), static_cast<int32_t>(str.size()),
    &err
  );
  if (u_failed(err)) return str;

  const auto mapper = upper ? api.u_strToUpper : api.u_strToLower;
  err = kUZeroError;
  int32_t mapped_len = mapper(nullptr, 0, u16.data(), u16_len, "", &err);
  if (err != kUBufferOverflowError && u_failed(err)) return str;

  std::u16string mapped(static_cast<std::size_t>(mapped_len), u'\0');
  err = kUZeroError;
  mapped_len = mapper(mapped.data(), mapped_len, u16.data(), u16_len, "", &err);
  if (u_failed(err)) return str;

  err = kUZeroError;
  int32_t u8_len = 0;
  api.u_strToUTF8(nullptr, 0, &u8_len, mapped.data(), mapped_len, &err);
  if (err != kUBufferOverflowError && u_failed(err)) return str;

  std::string out(static_cast<std::size_t>(u8_len), '\0');
  err = kUZeroError;
  api.u_strToUTF8(out.data(), u8_len, &u8_len, mapped.data(), mapped_len, &err);
  if (u_failed(err)) return str;
  out.resize(static_cast<std::size_t>(u8_len));
  return out;
}

auto has_arabic_codepoints(const std::u16string& input) -> bool {
  for (char16_t ch : input) {
    if (
      (ch >= 0x0600 && ch <= 0x077F) || (ch >= 0x08A0 && ch <= 0x08FF) ||
      (ch >= 0xFB50 && ch <= 0xFEFF)
    ) {
      return true;
    }
  }
  return false;
}

}  // namespace

namespace mln::util::i18n {

auto isDigit(char16_t chr) -> bool {
  if (chr < 0x80) return chr >= u'0' && chr <= u'9';
  const auto& api = icu();
  return api.ready && api.u_charType(static_cast<UChar32>(chr)) == 9;
}

auto isUppercase(char16_t chr) -> bool {
  if (chr < 0x80) return chr >= u'A' && chr <= u'Z';
  const auto& api = icu();
  return api.ready && api.u_charType(static_cast<UChar32>(chr)) == 1;
}

auto isPunctuationOrSymbol(char16_t chr) -> bool {
  const auto& api = icu();
  if (!api.ready) return false;
  const int8_t cat = api.u_charType(static_cast<UChar32>(chr));
  return cat >= 19 && cat <= 29;
}

}  // namespace mln::util::i18n

namespace mln::platform {

auto uppercase(const std::string& str) -> std::string {
  return transform_case_utf8(str, true);
}

auto lowercase(const std::string& str) -> std::string {
  return transform_case_utf8(str, false);
}

}  // namespace mln::platform

namespace mln {

class BiDiImpl {
 public:
  BiDiImpl() {
    const auto& api = icu();
    if (api.ready) {
      bidiText = api.ubidi_open();
      bidiLine = api.ubidi_open();
    }
  }

  ~BiDiImpl() {
    const auto& api = icu();
    if (api.ready) {
      if (bidiText != nullptr) api.ubidi_close(bidiText);
      if (bidiLine != nullptr) api.ubidi_close(bidiLine);
    }
  }

  UBiDi* bidiText = nullptr;
  UBiDi* bidiLine = nullptr;
};

BiDi::BiDi() : impl(std::make_unique<BiDiImpl>()) {}
BiDi::~BiDi() = default;

auto applyArabicShaping(const std::u16string& input) -> std::u16string {
  if (!has_arabic_codepoints(input)) return input;
  auto* jvm = mln::platform::android::java_vm();
  if (jvm == nullptr) return input;

  JNIEnv* env = nullptr;
  bool detach = false;
  const jint status =
    jvm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
  if (status == JNI_EDETACHED) {
    if (jvm->AttachCurrentThread(&env, nullptr) != JNI_OK) return input;
    detach = true;
  } else if (status != JNI_OK || env == nullptr) {
    return input;
  }

  std::u16string result = input;
  jclass cls = env->FindClass("android/icu/text/ArabicShaping");
  if (cls != nullptr) {
    jmethodID ctor = env->GetMethodID(cls, "<init>", "(I)V");
    jmethodID shape =
      env->GetMethodID(cls, "shape", "(Ljava/lang/String;)Ljava/lang/String;");
    if (ctor != nullptr && shape != nullptr) {
      // LETTERS_SHAPE (0x8) | TEXT_DIRECTION_LOGICAL (0x4)
      jobject shaper = env->NewObject(cls, ctor, static_cast<jint>(0x0c));
      if (shaper != nullptr && !env->ExceptionCheck()) {
        jstring j_in = env->NewString(
          reinterpret_cast<const jchar*>(input.data()),
          static_cast<jsize>(input.size())
        );
        if (j_in != nullptr) {
          auto j_out =
            static_cast<jstring>(env->CallObjectMethod(shaper, shape, j_in));
          if (j_out != nullptr && !env->ExceptionCheck()) {
            const jsize out_len = env->GetStringLength(j_out);
            const jchar* chars = env->GetStringChars(j_out, nullptr);
            if (chars != nullptr) {
              result.assign(
                reinterpret_cast<const char16_t*>(chars),
                static_cast<std::size_t>(out_len)
              );
              env->ReleaseStringChars(j_out, chars);
            }
            env->DeleteLocalRef(j_out);
          }
          env->DeleteLocalRef(j_in);
        }
        env->DeleteLocalRef(shaper);
      }
    }
    env->DeleteLocalRef(cls);
  }
  if (env->ExceptionCheck()) env->ExceptionClear();
  if (detach) jvm->DetachCurrentThread();
  return result;
}

void BiDi::mergeParagraphLineBreaks(std::set<std::size_t>& lineBreakPoints) {
  const auto& api = icu();
  if (!api.ready || impl->bidiText == nullptr) {
    return;
  }
  const int32_t paragraphCount = api.ubidi_countParagraphs(impl->bidiText);
  for (int32_t i = 0; i < paragraphCount; i++) {
    UErrorCode errorCode = kUZeroError;
    int32_t paragraphEndIndex = 0;
    api.ubidi_getParagraphByIndex(
      impl->bidiText, i, nullptr, &paragraphEndIndex, nullptr, &errorCode
    );
    if (u_failed(errorCode)) {
      throw std::runtime_error(
        std::string("ProcessedBiDiText::mergeParagraphLineBreaks: ") +
        error_name(errorCode)
      );
    }
    lineBreakPoints.insert(static_cast<std::size_t>(paragraphEndIndex));
  }
}

auto BiDi::applyLineBreaking(std::set<std::size_t> lineBreakPoints)
  -> std::vector<std::u16string> {
  mergeParagraphLineBreaks(lineBreakPoints);
  std::vector<std::u16string> transformedLines;
  transformedLines.reserve(lineBreakPoints.size());
  std::size_t start = 0;
  for (std::size_t lineBreakPoint : lineBreakPoints) {
    transformedLines.push_back(getLine(start, lineBreakPoint));
    start = lineBreakPoint;
  }
  return transformedLines;
}

auto BiDi::processText(
  const std::u16string& input, std::set<std::size_t> lineBreakPoints
) -> std::vector<std::u16string> {
  const auto& api = icu();
  if (!api.ready || impl->bidiText == nullptr) return {input};
  UErrorCode errorCode = kUZeroError;
  api.ubidi_setPara(
    impl->bidiText, input.c_str(), static_cast<int32_t>(input.size()),
    kUBiDiDefaultLtr, nullptr, &errorCode
  );
  if (u_failed(errorCode)) {
    throw std::runtime_error(
      std::string("BiDi::processText: ") + error_name(errorCode)
    );
  }
  return applyLineBreaking(std::move(lineBreakPoints));
}

auto BiDi::processStyledText(
  const StyledText& input, std::set<std::size_t> lineBreakPoints
) -> std::vector<StyledText> {
  return processStyledText(input, std::move(lineBreakPoints), input.first, {});
}

auto BiDi::splitStyledText(
  const StyledText& input, std::set<std::size_t> lineBreakPoints
) -> std::vector<StyledText> {
  const auto& api = icu();
  if (api.ready && impl->bidiText != nullptr) {
    UErrorCode errorCode = kUZeroError;
    api.ubidi_setPara(
      impl->bidiText, input.first.c_str(),
      static_cast<int32_t>(input.first.size()), kUBiDiDefaultLtr, nullptr,
      &errorCode
    );
    if (u_failed(errorCode)) {
      throw std::runtime_error(
        std::string("BiDi::splitStyledText: ") + error_name(errorCode)
      );
    }
    mergeParagraphLineBreaks(lineBreakPoints);
  }
  std::vector<StyledText> lines;
  std::size_t lineStartIndex = 0;
  for (std::size_t lineBreakPoint : lineBreakPoints) {
    lines.emplace_back(
      input.first.substr(lineStartIndex, lineBreakPoint - lineStartIndex),
      std::vector<uint8_t>(
        input.second.begin() + static_cast<std::ptrdiff_t>(lineStartIndex),
        input.second.begin() + static_cast<std::ptrdiff_t>(lineBreakPoint)
      )
    );
    lineStartIndex = lineBreakPoint;
  }
  return lines;
}

auto BiDi::processStyledText(
  const StyledText& input, std::set<std::size_t> lineBreakPoints,
  const std::u16string& bidiText, const std::vector<bool>& blockStyles
) -> std::vector<StyledText> {
  const auto& api = icu();
  if (!api.ready || impl->bidiText == nullptr) return {input};

  std::vector<StyledText> lines;
  const auto& inputText = input.first;
  const auto& styleIndices = input.second;
  const auto isBlock = [&](uint8_t style) {
    return style < blockStyles.size() && blockStyles[style];
  };

  UErrorCode errorCode = kUZeroError;
  api.ubidi_setPara(
    impl->bidiText, bidiText.c_str(), static_cast<int32_t>(bidiText.size()),
    kUBiDiDefaultLtr, nullptr, &errorCode
  );
  if (u_failed(errorCode)) {
    throw std::runtime_error(
      std::string("BiDi::processStyledText: ") + error_name(errorCode)
    );
  }

  mergeParagraphLineBreaks(lineBreakPoints);
  std::size_t lineStartIndex = 0;

  for (std::size_t lineBreakPoint : lineBreakPoints) {
    StyledText line;
    line.second.reserve(lineBreakPoint - lineStartIndex);

    errorCode = kUZeroError;
    api.ubidi_setLine(
      impl->bidiText, static_cast<int32_t>(lineStartIndex),
      static_cast<int32_t>(lineBreakPoint), impl->bidiLine, &errorCode
    );
    if (u_failed(errorCode)) {
      throw std::runtime_error(
        std::string("BiDi::processStyledText (setLine): ") +
        error_name(errorCode)
      );
    }

    errorCode = kUZeroError;
    const auto runCount =
      static_cast<uint32_t>(api.ubidi_countRuns(impl->bidiLine, &errorCode));
    if (u_failed(errorCode)) {
      throw std::runtime_error(
        std::string("BiDi::processStyledText (countRuns): ") +
        error_name(errorCode)
      );
    }

    for (uint32_t runIndex = 0; runIndex < runCount; runIndex++) {
      int32_t runLogicalStart = 0;
      int32_t runLength = 0;
      const int32_t direction = api.ubidi_getVisualRun(
        impl->bidiLine, static_cast<int32_t>(runIndex), &runLogicalStart,
        &runLength
      );
      const bool isReversed = direction == kUBiDiRtl;

      const std::size_t logicalStart =
        lineStartIndex + static_cast<std::size_t>(runLogicalStart);
      const std::size_t logicalEnd =
        logicalStart + static_cast<std::size_t>(runLength);
      if (isReversed) {
        std::size_t styleRunStart = logicalEnd;
        uint8_t currentStyleIndex = styleIndices.at(styleRunStart - 1);
        const auto addChunk =
          [&](std::size_t start, std::size_t end, uint8_t style) {
            std::u16string reversed = isBlock(style)
                                        ? inputText.substr(start, end - start)
                                        : writeReverse(inputText, start, end);
            line.first += reversed;
            line.second.insert(line.second.end(), reversed.size(), style);
          };
        for (std::size_t i = logicalEnd - 1; i >= logicalStart; i--) {
          if (currentStyleIndex != styleIndices.at(i) || i == logicalStart) {
            const bool splitFirst =
              i == logicalStart && currentStyleIndex != styleIndices.at(i) &&
              (isBlock(currentStyleIndex) || isBlock(styleIndices.at(i)));
            const std::size_t styleRunEnd =
              i == logicalStart && !splitFirst ? i : i + 1;
            addChunk(styleRunEnd, styleRunStart, currentStyleIndex);
            currentStyleIndex = styleIndices.at(i);
            styleRunStart = styleRunEnd;
            if (splitFirst) {
              addChunk(i, i + 1, currentStyleIndex);
              styleRunStart = i;
            }
          }
          if (i == 0) break;
        }
      } else {
        line.first +=
          input.first.substr(logicalStart, static_cast<std::size_t>(runLength));
        line.second.insert(
          line.second.end(),
          styleIndices.begin() + static_cast<std::ptrdiff_t>(logicalStart),
          styleIndices.begin() + static_cast<std::ptrdiff_t>(logicalEnd)
        );
      }
    }

    lines.push_back(std::move(line));
    lineStartIndex = lineBreakPoint;
  }

  return lines;
}

auto startsRightToLeft(const std::u16string& text) -> bool {
  const auto& api = icu();
  if (!api.ready) return false;
  for (const char16_t ch : text) {
    switch (api.u_charDirection(static_cast<UChar32>(ch))) {
      case 0:  // U_LEFT_TO_RIGHT
        return false;
      case 1:   // U_RIGHT_TO_LEFT
      case 13:  // U_RIGHT_TO_LEFT_ARABIC
        return true;
      default:
        break;
    }
  }
  return false;
}

auto BiDi::visualRuns(const std::u16string& input) -> std::vector<BiDiRun> {
  std::vector<BiDiRun> runs;
  if (input.empty()) return runs;
  const auto& api = icu();
  if (!api.ready || impl->bidiText == nullptr) return {{input, false}};

  UErrorCode errorCode = kUZeroError;
  api.ubidi_setPara(
    impl->bidiText, input.c_str(), static_cast<int32_t>(input.size()),
    kUBiDiDefaultLtr, nullptr, &errorCode
  );
  if (u_failed(errorCode)) return {{input, false}};

  const int32_t runCount = api.ubidi_countRuns(impl->bidiText, &errorCode);
  if (u_failed(errorCode) || runCount <= 0) return {{input, false}};

  runs.reserve(static_cast<std::size_t>(runCount));
  for (int32_t runIndex = 0; runIndex < runCount; runIndex++) {
    int32_t logicalStart = 0;
    int32_t length = 0;
    const int32_t direction =
      api.ubidi_getVisualRun(impl->bidiText, runIndex, &logicalStart, &length);
    if (length <= 0) continue;
    runs.push_back(
      {input.substr(
         static_cast<std::size_t>(logicalStart),
         static_cast<std::size_t>(length)
       ),
       direction == kUBiDiRtl}
    );
  }
  if (runs.empty()) runs.push_back({input, false});
  return runs;
}

auto BiDi::writeReverse(
  const std::u16string& input, std::size_t logicalStart, std::size_t logicalEnd
) -> std::u16string {
  const auto& api = icu();
  const auto logicalLength = static_cast<int32_t>(logicalEnd - logicalStart);
  if (!api.ready) return input.substr(logicalStart, logicalEnd - logicalStart);
  UErrorCode errorCode = kUZeroError;
  std::u16string outputText(static_cast<std::size_t>(logicalLength + 1), u'\0');
  const int32_t outputLength = api.ubidi_writeReverse(
    &input[logicalStart], logicalLength, outputText.data(), logicalLength + 1,
    kUBiDiDoMirroring | kUBiDiRemoveBidiControls, &errorCode
  );
  if (u_failed(errorCode)) {
    throw std::runtime_error(
      std::string("BiDi::writeReverse: ") + error_name(errorCode)
    );
  }
  outputText.resize(static_cast<std::size_t>(outputLength));
  return outputText;
}

auto BiDi::getLine(std::size_t start, std::size_t end) -> std::u16string {
  const auto& api = icu();
  if (!api.ready || impl->bidiText == nullptr) return {};
  UErrorCode errorCode = kUZeroError;
  api.ubidi_setLine(
    impl->bidiText, static_cast<int32_t>(start), static_cast<int32_t>(end),
    impl->bidiLine, &errorCode
  );
  if (u_failed(errorCode)) {
    throw std::runtime_error(
      std::string("BiDi::getLine (setLine): ") + error_name(errorCode)
    );
  }
  const int32_t outputLength = api.ubidi_getProcessedLength(impl->bidiLine);
  std::u16string outputText(static_cast<std::size_t>(outputLength), u'\0');
  const int32_t finalLength = api.ubidi_writeReordered(
    impl->bidiLine, outputText.data(), outputLength,
    kUBiDiDoMirroring | kUBiDiRemoveBidiControls, &errorCode
  );
  outputText.resize(static_cast<std::size_t>(finalLength));
  if (u_failed(errorCode)) {
    throw std::runtime_error(
      std::string("BiDi::getLine (writeReordered): ") + error_name(errorCode)
    );
  }
  return outputText;
}

namespace util {

auto convertUTF8ToUTF16(const std::string& str) -> std::u16string {
  if (str.empty()) return {};
  const auto& api = icu();
  if (!api.ready) {
    std::u16string out;
    out.reserve(str.size());
    for (unsigned char c : str) out.push_back(static_cast<char16_t>(c));
    return out;
  }
  UErrorCode err = kUZeroError;
  int32_t u16_len = 0;
  api.u_strFromUTF8(
    nullptr, 0, &u16_len, str.data(), static_cast<int32_t>(str.size()), &err
  );
  if (err != kUBufferOverflowError && u_failed(err)) return {};
  std::u16string u16(static_cast<std::size_t>(u16_len), u'\0');
  err = kUZeroError;
  api.u_strFromUTF8(
    u16.data(), u16_len, &u16_len, str.data(), static_cast<int32_t>(str.size()),
    &err
  );
  if (u_failed(err)) return {};
  u16.resize(static_cast<std::size_t>(u16_len));
  return u16;
}

auto convertUTF16ToUTF8(const std::u16string& str) -> std::string {
  if (str.empty()) return {};
  const auto& api = icu();
  if (!api.ready) {
    std::string out;
    out.reserve(str.size());
    for (char16_t c : str) out.push_back(static_cast<char>(c & 0x7Fu));
    return out;
  }
  UErrorCode err = kUZeroError;
  int32_t u8_len = 0;
  api.u_strToUTF8(
    nullptr, 0, &u8_len, str.data(), static_cast<int32_t>(str.size()), &err
  );
  if (err != kUBufferOverflowError && u_failed(err)) return {};
  std::string u8(static_cast<std::size_t>(u8_len), '\0');
  err = kUZeroError;
  api.u_strToUTF8(
    u8.data(), u8_len, &u8_len, str.data(), static_cast<int32_t>(str.size()),
    &err
  );
  if (u_failed(err)) return {};
  u8.resize(static_cast<std::size_t>(u8_len));
  return u8;
}

}  // namespace util

}  // namespace mln
