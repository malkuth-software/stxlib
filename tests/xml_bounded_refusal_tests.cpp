// A bounded-only build's consumer (STXLIB_XML_BOUNDED_ONLY, xml.hpp): only
// compiled, never run (CMakeLists.txt, ctests stxlib_xml_bounded_only_*).
// As it stands it uses the bounded forms and must compile. With
// STXLIB_XML_REFUSAL_READ it also calls read(), and with
// STXLIB_XML_REFUSAL_STRING_WRITER it builds the Utf8String writer; each
// must fail to compile, because neither exists in such a build, so nothing
// there allocates by accident.

#include "stxlib/text.hpp"
#include "stxlib/xml.hpp"

namespace {

constexpr stxlib::xml::StorageLimits limits{.maximum_nodes = 16,
                                            .maximum_attributes = 8,
                                            .maximum_arena_bytes = 256,
                                            .maximum_depth = 8,
                                            .maximum_entity_bytes = 0,
                                            .locations = false};
stxlib::xml::StorageBlock<stxlib::xml::storage_bytes(limits)> storage_block{};
stxlib::xml::StorageBlock<stxlib::xml::writer_storage_bytes(8, 256)> writer_block{};

[[maybe_unused]] stxlib::xml::Error use_bounded_forms(const stxlib::View<char> input) {
    stxlib::xml::Storage storage{};
    if (storage.set_up(storage_block.bytes, sizeof(storage_block.bytes), limits) != stxlib::xml::SetUp::accepted) {
        return stxlib::xml::Error::storage_not_ready;
    }
    stxlib::xml::Limits read_limits{};
    read_limits.maximum_depth = 8;
    const stxlib::xml::ReadResult result = storage.read(input, read_limits, stxlib::xml::ReadMode::strict);
    const stxlib::xml::Document* const document = result.document();
    if (document == nullptr) return (*result.error()).error;
    stxlib::xml::Writer writer(writer_block.bytes, sizeof(writer_block.bytes), stxlib::xml::WriteOptions{},
                               read_limits);
    writer.copy(*document, (*document).root());
#if defined(STXLIB_XML_REFUSAL_READ)
    const stxlib::xml::ReadResult allocating = stxlib::xml::read(input);
    static_cast<void>(allocating);
#endif
#if defined(STXLIB_XML_REFUSAL_STRING_WRITER)
    stxlib::Utf8String output;
    stxlib::xml::Writer string_writer(output, stxlib::xml::WriteOptions{}, read_limits);
    static_cast<void>(string_writer.finish());
#endif
    const stxlib::xml::Error error = writer.finish();
    return error;
}

} // namespace
