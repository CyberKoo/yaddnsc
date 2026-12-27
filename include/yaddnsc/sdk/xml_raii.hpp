#ifndef YADDNSC_SDK_XML_RAII_HPP
#define YADDNSC_SDK_XML_RAII_HPP

#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <libxml/parser.h>
#include <libxml/tree.h>
#include <libxml/xpath.h>
#include <libxml/xpathInternals.h>

/// RAII wrappers for libxml2 C types.
///
/// These ensure that xmlDoc, xmlXPathContext, and xmlXPathObject are
/// automatically freed when they go out of scope, eliminating manual
/// cleanup and providing exception safety.
namespace yaddnsc::sdk::xml {

struct XmlTextDeleter {
    static void operator()(xmlChar* text) noexcept { xmlFree(text); }
};

using UniqueXmlText = std::unique_ptr<xmlChar, XmlTextDeleter>;

struct XmlDocDeleter {
    static void operator()(xmlDoc* doc) noexcept { xmlFreeDoc(doc); }
};

using UniqueXmlDoc = std::unique_ptr<xmlDoc, XmlDocDeleter>;

struct XPathCtxDeleter {
    static void operator()(xmlXPathContext* ctx) noexcept { xmlXPathFreeContext(ctx); }
};

using UniqueXPathCtx = std::unique_ptr<xmlXPathContext, XPathCtxDeleter>;

struct XPathObjDeleter {
    static void operator()(xmlXPathObject* obj) noexcept { xmlXPathFreeObject(obj); }
};

using UniqueXPathObj = std::unique_ptr<xmlXPathObject, XPathObjDeleter>;

/// An XML document parsed and ready for XPath queries.
///
/// Owns the document and its XPath context, so the common provider-response
/// patterns — one text node at a path, or the text of every matching node —
/// do not repeat the parse/context/node-set plumbing at each call site.
/// Confine each document and its mutable XPath context to one thread;
/// independent documents may be used concurrently.
class XmlDocument {
public:
    XmlDocument(XmlDocument&&) noexcept = default;

    XmlDocument& operator=(XmlDocument&& other) noexcept {
        if (this != &other) {
            // Release XPath context before its owning document.
            ctx_.reset();
            doc_ = std::move(other.doc_);
            ctx_ = std::move(other.ctx_);
        }
        return *this;
    }

    XmlDocument(const XmlDocument&) = delete;
    XmlDocument& operator=(const XmlDocument&) = delete;
    ~XmlDocument() noexcept = default;

    /// Parse @p body. Returns nullopt when libxml2 rejects the document or
    /// the XPath context cannot be created.
    [[nodiscard]] static std::optional<XmlDocument> parse(std::string_view body) {
        if (body.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            return std::nullopt;
        }
        UniqueXmlDoc doc(xmlReadMemory(body.data(), static_cast<int>(body.size()), nullptr, nullptr, 0));
        if (!doc) {
            return std::nullopt;
        }
        UniqueXPathCtx ctx(xmlXPathNewContext(doc.get()));
        if (!ctx) {
            return std::nullopt;
        }
        return XmlDocument(std::move(doc), std::move(ctx));
    }

    /// Register @p prefix for namespace @p uri so XPath expressions can use
    /// `prefix:element`. Returns false when registration fails.
    [[nodiscard]] bool register_ns(const char* prefix, const char* uri) const noexcept {
        return xmlXPathRegisterNs(ctx_.get(), reinterpret_cast<const xmlChar*>(prefix),
                                  reinterpret_cast<const xmlChar*>(uri)) == 0;
    }

    /// Text content of the first node matching @p xpath, if there is one.
    [[nodiscard]] std::optional<std::string> first_text(const char* xpath) const {
        const UniqueXPathObj result = eval(xpath);
        if (!result || result->nodesetval == nullptr || result->nodesetval->nodeNr == 0) {
            return std::nullopt;
        }
        const UniqueXmlText text(xmlNodeGetContent(result->nodesetval->nodeTab[0]));
        if (text == nullptr) {
            return std::nullopt;
        }
        std::string value(reinterpret_cast<const char*>(text.get()));
        return value;
    }

    /// Text content of every node matching @p xpath, in document order.
    [[nodiscard]] std::vector<std::string> all_text(const char* xpath) const {
        std::vector<std::string> values;
        const UniqueXPathObj result = eval(xpath);
        if (!result || result->nodesetval == nullptr) {
            return values;
        }
        if (result->nodesetval->nodeNr > 0) {
            values.reserve(static_cast<std::size_t>(result->nodesetval->nodeNr));
        }
        for (int i = 0; i < result->nodesetval->nodeNr; ++i) {
            const UniqueXmlText text(xmlNodeGetContent(result->nodesetval->nodeTab[i]));
            if (text != nullptr) {
                values.emplace_back(reinterpret_cast<const char*>(text.get()));
            }
        }
        return values;
    }

    /// Raw XPath evaluation for traversals the text helpers do not cover.
    [[nodiscard]] UniqueXPathObj eval(const char* xpath) const {
        return UniqueXPathObj(xmlXPathEvalExpression(reinterpret_cast<const xmlChar*>(xpath), ctx_.get()));
    }

private:
    XmlDocument(UniqueXmlDoc doc, UniqueXPathCtx ctx) noexcept : doc_(std::move(doc)), ctx_(std::move(ctx)) {}

    UniqueXmlDoc doc_;
    UniqueXPathCtx ctx_;
};

}  // namespace yaddnsc::sdk::xml

#endif  // YADDNSC_SDK_XML_RAII_HPP
