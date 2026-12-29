#include "airprint_ipp.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string_view>
#include <strings.h>

namespace esphome::usbip::airprint {
namespace {
using View = std::string_view;

View trim(View s) {
  while (!s.empty() && isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
  while (!s.empty() && isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
  return s;
}

View next(View &s, char delim) {
  size_t split = s.find(delim);
  auto part = s.substr(0, split);
  s.remove_prefix(split == View::npos ? s.size() : split + 1);
  return trim(part);
}

bool equal(View s, const char *text) {
  return s.size() == strlen(text) && !strncasecmp(s.data(), text, s.size());
}

template<size_t N> void copy_field(char (&dst)[N], View value) {
  size_t n = std::min(N - 1, value.size());
  if (n) memcpy(dst, value.data(), n);
  dst[n] = '\0';
}

// IPP/1.1 and 2.0 operations, status codes and value tags (RFC 8010/8011).
enum Operation : uint16_t {
  PRINT_JOB = 0x02, VALIDATE_JOB = 0x04, CREATE_JOB = 0x05, SEND_DOCUMENT = 0x06,
  CANCEL_JOB = 0x08, GET_JOB_ATTRIBUTES = 0x09, GET_JOBS = 0x0a,
  GET_PRINTER_ATTRIBUTES = 0x0b, CLOSE_JOB = 0x3b, IDENTIFY_PRINTER = 0x3c
};
enum Status : uint16_t {
  OK = 0, BAD_REQUEST = 0x0400, NOT_POSSIBLE = 0x0404, NOT_FOUND = 0x0406,
  TOO_LARGE = 0x0408, FORMAT = 0x040a, ATTRIBUTES = 0x040b, DOCUMENT_ERROR = 0x0411,
  UNSUPPORTED = 0x0501, UNAVAILABLE = 0x0502, VERSION = 0x0503, BUSY = 0x0507
};
enum Tag : uint8_t {
  OP = 1, JOB = 2, END = 3, PRINTER = 4, INTEGER = 0x21, BOOLEAN = 0x22, ENUM = 0x23,
  OCTETS = 0x30, RESOLUTION = 0x32, RANGE = 0x33, COLLECTION = 0x34, END_COLLECTION = 0x37,
  TEXT = 0x41, NAME = 0x42, KEYWORD = 0x44, URI = 0x45, CHARSET = 0x47,
  LANGUAGE = 0x48, MIME = 0x49, MEMBER = 0x4a
};
uint16_t get16(const uint8_t *p) { return (uint16_t(p[0]) << 8) | p[1]; }
uint32_t get32(const uint8_t *p) { return (uint32_t(get16(p)) << 16) | get16(p + 2); }
void put16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }

struct Request {
  uint16_t version{0x0101}, op{};
  uint32_t id{}, job{};
  View language{"en"}, format, which;
  View requested[64];
  size_t count{};
  bool requested_any{}, all{}, catalog{}, description{}, job_template{}, supported{true};

  bool wants(View name) const {
    // IPP excludes the potentially large media catalog from the default
    // reply and even from "all". PrintKit can request it separately.
    if (name == "media-col-database") return catalog;
    if (!requested_any || all || (description && job_template)) return true;
    for (size_t i = 0; i < count; ++i) if (requested[i] == name) return true;
    if (description || job_template) {
      for (View prefix : {"copies-", "finishings-", "job-hold-", "job-priority-", "job-sheets-",
                          "media-", "multiple-document-handling-", "number-up-", "orientation-requested-",
                          "page-ranges-", "print-", "printer-resolution-", "sides-", "output-bin-"}) {
        if (name.substr(0, prefix.size()) == prefix) return job_template;
      }
      return description;
    }
    return false;
  }

  Status parse(RequestBody &body) {
    const auto *buf = body.data.get();
    if (!buf || body.size < 9) return BAD_REQUEST;
    version = get16(buf);
    op = get16(buf + 2);
    id = get32(buf + 4);
    if (version != 0x0100 && version != 0x0101 && version != 0x0200) return VERSION;
    if (!id || buf[8] != OP) return BAD_REQUEST;

    const size_t end = std::min(MAX_ATTRIBUTES, body.size);
    size_t i = 9;
    auto field = [&](View &v) {
      if (end - i < 2) return false;
      size_t n = get16(buf + i);
      i += 2;
      if (n > end - i) return false;
      v = View(reinterpret_cast<const char *>(buf + i), n);
      i += n;
      return true;
    };
    View name;
    bool charset = false, lang = false;
    while (i < end) {
      const uint8_t tag = buf[i++];
      if (tag == END) {
        body.offset = i;
        return charset && lang ? OK : BAD_REQUEST;
      }
      if (tag < 0x10) { name = {}; continue; }
      View key, value;
      if (!field(key) || !field(value)) return BAD_REQUEST;
      if (!key.empty()) name = key;
      if (name == "attributes-charset" && tag == CHARSET) charset = !value.empty();
      if (name == "attributes-natural-language" && tag == LANGUAGE && !value.empty() && value.size() <= 32) {
        language = value;
        lang = true;
      }
      if (name == "requested-attributes" && tag == KEYWORD) {
        requested_any = true;
        if (value == "media-col-database") catalog = true;
        else if (value == "printer-description") description = true;
        else if (value == "job-template") job_template = true;
        else if (value == "all" || count == 64) all = true;
        else requested[count++] = value;
      }
      if (name == "job-id" && tag == INTEGER && value.size() == 4)
        job = get32(reinterpret_cast<const uint8_t *>(value.data()));
      if (name == "job-uri" && tag == URI && !job) {
        size_t slash = value.rfind('/');
        if (slash == View::npos) return BAD_REQUEST;
        for (char c : value.substr(slash + 1)) {
          if (c < '0' || c > '9' || job > 214748364U) return BAD_REQUEST;
          job = job * 10 + c - '0';
        }
      }
      if (name == "document-format" && tag == MIME) format = value;
      if (name == "which-jobs" && tag == KEYWORD) which = value;
      if (name == "copies" && tag == INTEGER && value.size() == 4 &&
          get32(reinterpret_cast<const uint8_t *>(value.data())) != 1) supported = false;
      if (name == "sides" && tag == KEYWORD && value != "one-sided") supported = false;
      if (name == "compression" && tag == KEYWORD && value != "none") supported = false;
      if (name == "last-document" && tag == BOOLEAN && value.size() == 1 && !value[0]) supported = false;
      if (name == "media" && tag == KEYWORD && value != "iso_a4_210x297mm" && value != "A4" &&
          value != "iso_a4_210x297mm_auto_stationery") supported = false;
    }
    return BAD_REQUEST;
  }
};

class Response {
 public:
  Response(uint8_t *dst, const Request &req, Status status) : buf_(dst), req_(req) {
    put16(dst, status == VERSION ? 0x0200 : req.version);
    put16(dst + 2, status);
    put32(dst + 4, req.id);
    group(OP);
    str(CHARSET, "attributes-charset", "utf-8");
    str(LANGUAGE, "attributes-natural-language", req.language);
  }

  void group(Tag tag) {
    if (size_ < MAX_RESPONSE) buf_[size_++] = tag;
    else failed_ = true;
    filter_ = tag == PRINTER;
    emit_ = true;
  }
  size_t finish() {
    group(END);
    return failed_ ? 0 : size_;
  }
  void raw(Tag tag, View name, const void *p, size_t n) {
    if (!name.empty()) emit_ = !filter_ || req_.wants(name);
    if (!emit_) return;
    if (size_ + name.size() + n + 5 > MAX_RESPONSE) { failed_ = true; return; }
    buf_[size_++] = tag;
    put16(buf_ + size_, name.size());
    size_ += 2;
    if (!name.empty()) memcpy(buf_ + size_, name.data(), name.size());
    size_ += name.size();
    put16(buf_ + size_, n);
    size_ += 2;
    if (n) memcpy(buf_ + size_, p, n);
    size_ += n;
  }
  void str(Tag tag, View name, View value) { raw(tag, name, value.data(), value.size()); }
  void number(Tag tag, View name, uint32_t v) {
    uint8_t b[4];
    put32(b, v);
    raw(tag, name, b, sizeof(b));
  }
  void boolean(View name, bool v) {
    uint8_t b = v;
    raw(BOOLEAN, name, &b, 1);
  }
  void range(View name, uint32_t lo, uint32_t hi) {
    uint8_t b[8];
    put32(b, lo);
    put32(b + 4, hi);
    raw(RANGE, name, b, sizeof(b));
  }
  void dpi(View name, uint32_t value) {
    uint8_t b[9];
    put32(b, value);
    put32(b + 4, value);
    b[8] = 3;
    raw(RESOLUTION, name, b, sizeof(b));
  }
  void keywords(View name, std::initializer_list<View> list) {
    for (auto v : list) {
      str(KEYWORD, name, v);
      name = {};
    }
  }
  void member(View key) { str(MEMBER, {}, key); }
  void begin(View name) { raw(COLLECTION, name, nullptr, 0); }
  void end() { raw(END_COLLECTION, {}, nullptr, 0); }

 private:
  uint8_t *buf_;
  const Request &req_;
  size_t size_{8};
  bool filter_{}, emit_{true}, failed_{};
};

constexpr View A4 = "iso_a4_210x297mm";
constexpr View A4_TRAY = "iso_a4_210x297mm_auto_stationery";
void media_size(Response &r, View name) {
  r.begin(name);
  r.member("x-dimension");
  r.number(INTEGER, {}, 21000);
  r.member("y-dimension");
  r.number(INTEGER, {}, 29700);
  r.end();
}

// PrintKit builds its paper list from these nested collections and matching
// margin fields before it will submit a job.
void media(Response &r, View name, bool tray) {
  r.begin(name);
  r.member("media-key");
  r.str(KEYWORD, {}, tray ? A4_TRAY : A4);
  r.member("media-size");
  media_size(r, {});
  r.member("media-size-name");
  r.str(KEYWORD, {}, A4);
  for (auto edge : {"media-bottom-margin", "media-left-margin", "media-right-margin", "media-top-margin"}) {
    r.member(edge);
    r.number(INTEGER, {}, 300);
  }
  if (tray) {
    r.member("media-source");
    r.str(KEYWORD, {}, "auto");
    r.member("media-type");
    r.str(KEYWORD, {}, "stationery");
  }
  r.end();
}

void capabilities(Response &r, const Printer &p, State state, bool online, uint32_t seconds) {
  const bool busy = state == State::PRINTING || state == State::PENDING;
  r.group(PRINTER);
  r.str(URI, "printer-uri-supported", p.uri);
  r.str(KEYWORD, "uri-security-supported", "none");
  r.str(KEYWORD, "uri-authentication-supported", "none");
  r.str(NAME, "printer-name", "AirUSB Printer");
  r.number(ENUM, "printer-state", busy ? 4 : online ? 3 : 5);
  r.str(KEYWORD, "printer-state-reasons", online || busy ? "none" : "paused");
  r.str(TEXT, "printer-state-message", busy ? "Printing." : online ? "Idle." : "USB/IP attached.");
  r.str(TEXT, "printer-info", "AirUSB");
  char more_info[136];
  snprintf(more_info, sizeof(more_info), "http%s", p.uri + 3);
  r.str(URI, "printer-more-info", more_info);
  r.str(TEXT, "printer-make-and-model", p.description);
  r.str(URI, "printer-uuid", p.uuid);
  r.keywords("ipp-versions-supported", {"1.1", "2.0"});
  r.str(MIME, "document-format-supported", "image/urf");
  r.str(MIME, {}, "application/octet-stream");
  r.str(MIME, "document-format-default", "image/urf");
  r.str(KEYWORD, "pdl-override-supported", "not-attempted");
  View op_name = "operations-supported";
  for (auto op : {PRINT_JOB, VALIDATE_JOB, CREATE_JOB, SEND_DOCUMENT, CANCEL_JOB,
                  GET_JOB_ATTRIBUTES, GET_JOBS, GET_PRINTER_ATTRIBUTES, CLOSE_JOB, IDENTIFY_PRINTER}) {
    r.number(ENUM, op_name, op);
    op_name = {};
  }

  r.str(KEYWORD, "media-supported", A4);
  r.str(KEYWORD, "media-default", A4);
  r.str(KEYWORD, "media-ready", A4);
  media(r, "media-col-default", true);
  media(r, "media-col-ready", true);
  media(r, "media-col-database", false);
  media_size(r, "media-size-supported");
  r.keywords("media-col-supported", {"media-key", "media-size", "media-size-name", "media-bottom-margin",
                                     "media-left-margin", "media-right-margin", "media-top-margin",
                                     "media-source", "media-type"});
  for (auto edge : {"media-bottom-margin-supported", "media-left-margin-supported", "media-right-margin-supported",
                    "media-top-margin-supported"}) r.number(INTEGER, edge, 300);
  r.keywords("media-key-supported", {A4, A4_TRAY});
  r.str(KEYWORD, "media-type-supported", "stationery");
  r.str(KEYWORD, "media-source-supported", "auto");
  r.str(OCTETS, "printer-input-tray",
        "type=sheetFeedAutoRemovableTray;mediafeed=0;mediaxfeed=0;maxcapacity=-2;level=-2;status=0;name=auto");
  r.str(OCTETS, "printer-output-tray",
        "type=unRemovableBin;maxcapacity=-2;remaining=-2;status=0;name=face-up;stackingorder=firstToLast;pagedelivery=faceUp;");
  r.number(ENUM, "landscape-orientation-requested-preferred", 4);
  r.str(KEYWORD, "print-content-optimize-supported", "auto");
  r.str(KEYWORD, "print-content-optimize-default", "auto");
  r.str(KEYWORD, "print-rendering-intent-supported", "auto");
  r.str(KEYWORD, "print-rendering-intent-default", "auto");
  r.keywords("print-scaling-supported", {"auto", "fit", "fill", "none"});
  r.str(KEYWORD, "print-scaling-default", "auto");
  r.dpi("printer-resolution-supported", 300);
  r.dpi({}, 360);
  r.dpi("printer-resolution-default", 300);
  View urf(URF), token = "urf-supported";
  while (!urf.empty()) {
    r.str(KEYWORD, token, next(urf, ','));
    token = {};
  }
  r.dpi("pwg-raster-document-resolution-supported", 300);
  r.dpi({}, 360);
  r.keywords("pwg-raster-document-type-supported", {"sgray_8", "srgb_8"});
  char id[160];
  snprintf(id, sizeof(id), "MFG:%s;MDL:%s;CMD:ESCPR1;", p.make, p.model);
  r.str(TEXT, "printer-device-id", id);
  r.str(KEYWORD, "sides-supported", "one-sided");
  r.str(KEYWORD, "sides-default", "one-sided");
  r.range("copies-supported", 1, 1);
  r.number(INTEGER, "copies-default", 1);
  r.boolean("color-supported", true);
  r.keywords("print-color-mode-supported", {"auto", "color", "monochrome"});
  r.str(KEYWORD, "print-color-mode-default", "auto");
  r.number(ENUM, "print-quality-supported", 4);
  r.number(ENUM, "print-quality-default", 4);
  r.number(ENUM, "orientation-requested-default", 3);
  r.number(ENUM, "orientation-requested-supported", 3);
  r.number(ENUM, {}, 4);
  r.keywords("job-creation-attributes-supported", {"copies", "media", "media-col", "sides", "print-color-mode",
                                                   "print-quality", "printer-resolution", "document-format"});
  r.number(INTEGER, "queued-job-count", busy ? 1 : 0);
  r.boolean("multiple-document-jobs-supported", false);
  r.boolean("page-ranges-supported", false);
  r.number(INTEGER, "printer-up-time", seconds);
  r.boolean("printer-is-accepting-jobs", online && !busy);
  r.str(CHARSET, "charset-configured", "utf-8");
  r.str(CHARSET, "charset-supported", "utf-8");
  r.str(LANGUAGE, "natural-language-configured", "en");
  r.str(LANGUAGE, "generated-natural-language-supported", "en");
  r.str(KEYWORD, "compression-supported", "none");
  r.str(TEXT, "printer-location", "Network");
  r.number(ENUM, "finishings-default", 3);
  r.number(ENUM, "finishings-supported", 3);
  r.str(KEYWORD, "output-bin-default", "face-up");
  r.str(KEYWORD, "output-bin-supported", "face-up");
  r.number(INTEGER, "printer-state-change-time", seconds);
  r.number(INTEGER, "printer-config-change-time", 1);
  r.str(KEYWORD, "printer-kind", "document");
  r.str(KEYWORD, "identify-actions-supported", "display");
  r.str(KEYWORD, "identify-actions-default", "display");
  r.keywords("which-jobs-supported", {"completed", "not-completed", "all"});
  r.boolean("job-ids-supported", true);
  r.range("job-k-octets-supported", 0, MAX_DOCUMENT / 1024);
  r.number(INTEGER, "multiple-operation-time-out", 60);
  r.str(KEYWORD, "multiple-operation-time-out-action", "abort-job");
  r.keywords("multiple-document-handling-supported",
             {"separate-documents-uncollated-copies", "separate-documents-collated-copies"});
  r.number(INTEGER, "job-priority-supported", 1);
  r.number(INTEGER, "job-priority-default", 50);
  r.str(KEYWORD, "job-sheets-supported", "none");
  r.str(NAME, "job-sheets-default", "none");
  r.str(KEYWORD, "printer-get-attributes-supported", "document-format");
  r.boolean("preferred-attributes-supported", false);
}

void job_attributes(Response &r, const Printer &p, int32_t id, State state) {
  r.group(JOB);
  r.number(INTEGER, "job-id", id);
  char uri[160];
  snprintf(uri, sizeof(uri), "%s/%ld", p.uri, (long) id);
  r.str(URI, "job-uri", uri);
  r.str(URI, "job-printer-uri", p.uri);
  r.number(ENUM, "job-state", uint8_t(state));
  r.str(KEYWORD, "job-state-reasons",
        state == State::PENDING ? "job-data-insufficient" :
        state == State::PRINTING ? "job-printing" :
        state == State::COMPLETED ? "job-completed-successfully" :
        state == State::CANCELED ? "job-canceled-by-user" : "aborted-by-system");
}
}  // namespace

bool identify(const char *id, const char *hostname, const uint8_t mac[6], Printer &p) {
  p = {};
  bool escpr = false;
  View fields(id);
  while (!fields.empty()) {
    View value = next(fields, ';');
    View name = next(value, ':');
    value = trim(value);
    if (equal(name, "MFG") || equal(name, "MANUFACTURER")) copy_field(p.make, value);
    if (equal(name, "MDL") || equal(name, "MODEL")) copy_field(p.model, value);
    if (equal(name, "CMD") || equal(name, "COMMAND SET"))
      while (!value.empty()) if (equal(next(value, ','), "ESCPR1")) escpr = true;
  }
  if (!escpr || strcasecmp(p.make, "EPSON") || !p.model[0]) return false;
  if (!strncasecmp(p.model, p.make, strlen(p.make))) copy_field(p.description, p.model);
  else snprintf(p.description, sizeof(p.description), "%s %s", p.make, p.model);
  snprintf(p.uri, sizeof(p.uri), "ipp://%s.local:631/ipp/print", hostname);
  snprintf(p.uuid, sizeof(p.uuid), "urn:uuid:41757355-4200-3000-8000-%02x%02x%02x%02x%02x%02x",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return true;
}

size_t Protocol::respond(RequestBody &body, const Printer &p, Output &out, uint32_t now_ms, uint8_t *reply) {
  Request req;
  auto status = [&](Status s) { return Response(reply, req, s).finish(); };
  const auto result = req.parse(body);
  if (result != OK) return status(result);

  State current = state();
  if (current == State::PENDING && (now_ms - pending_since_ >= 60000 || generation_ != p.generation)) {
    state_.store(State::ABORTED);
    current = State::ABORTED;
  }
  const bool online = out.available(p.generation);
  const bool active = current == State::PRINTING || current == State::PENDING;
  const bool same_job = current != State::NONE && generation_ == p.generation && req.job == uint32_t(job_);
  auto report = [&](State s) {
    Response r(reply, req, OK);
    job_attributes(r, p, job_, s);
    return r.finish();
  };

  switch (req.op) {
    case GET_PRINTER_ATTRIBUTES: {
      Response r(reply, req, OK);
      capabilities(r, p, current, online, now_ms / 1000);
      return r.finish();
    }
    case GET_JOBS: {
      bool match = req.which == "all" || (active && (req.which.empty() || req.which == "not-completed")) ||
                   (!active && req.which == "completed") || (current == State::PENDING && req.which == "pending") ||
                   (current == State::PRINTING && req.which == "processing") ||
                   (current == State::ABORTED && req.which == "aborted") ||
                   (current == State::CANCELED && req.which == "canceled");
      if (match && current != State::NONE && generation_ == p.generation) return report(current);
      return status(OK);
    }
    case GET_JOB_ATTRIBUTES:
      if (!same_job) return status(NOT_FOUND);
      return report(current);
    case CANCEL_JOB:
      if (!same_job) return status(NOT_FOUND);
      // A submitted ESC/P-R page cannot be recalled.
      if (current != State::PENDING) return status(NOT_POSSIBLE);
      state_.store(State::CANCELED);
      return status(OK);
    case CLOSE_JOB:
      if (!same_job) return status(NOT_FOUND);
      return status(current == State::PRINTING || current == State::COMPLETED ? OK : NOT_POSSIBLE);
    case IDENTIFY_PRINTER:
      return status(OK);
    case VALIDATE_JOB:
    case CREATE_JOB:
    case PRINT_JOB:
    case SEND_DOCUMENT:
      break;
    default:
      return status(UNSUPPORTED);
  }

  if (!req.supported) return status(ATTRIBUTES);
  if (!req.format.empty() && !equal(req.format, "image/urf") &&
      !equal(req.format, "application/octet-stream")) return status(FORMAT);
  if (req.op == VALIDATE_JOB) return status(OK);
  if (req.op == SEND_DOCUMENT) {
    if (!same_job) return status(NOT_FOUND);
    if (current != State::PENDING) return status(NOT_POSSIBLE);
  } else if (active) {
    return status(BUSY);
  }
  if (!online) return status(BUSY);

  auto new_job = [&] {
    generation_ = p.generation;
    job_ = job_ == INT32_MAX ? 1 : job_ + 1;
  };
  if (req.op == CREATE_JOB) {
    new_job();
    pending_since_ = now_ms;
    state_.store(State::PENDING);
    return report(State::PENDING);
  }

  const size_t length = body.size - body.offset;
  if (length > MAX_DOCUMENT) return status(TOO_LARGE);
  if (length < 44 || memcmp(body.data.get() + body.offset, "UNIRAST\0", 8)) return status(DOCUMENT_ERROR);
  if (req.op == PRINT_JOB) new_job();
  // Build the response while the request views still point into our buffer.
  // The worker may free that buffer before start() returns successfully.
  const size_t n = report(State::PRINTING);
  state_.store(State::PRINTING);
  if (!out.start(body, p.generation)) {
    state_.store(req.op == SEND_DOCUMENT ? State::PENDING : State::ABORTED);
    return status(BUSY);
  }
  return n;
}

}  // namespace esphome::usbip::airprint
