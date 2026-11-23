#!/usr/bin/env python3
"""Unit tests for scripts/check_pi_parity.py."""
import sys
import unittest

from check_pi_parity import (
    check_repo,
    check_schema_parity,
    extract_cpp_record_field_strings,
    extract_cpp_string_array,
    extract_cpp_struct_fields,
    extract_documented_keys,
)


def _sample_fixtures():
    schema = {
        'properties': {
            '$schema': {'type': 'string'},
            'defaultModel': {'type': 'string'},
            'retry': {
                'type': 'object',
                'properties': {
                    'enabled': {'type': 'boolean'},
                    'maxDelayMs': {'type': 'number', 'deprecated': True},
                },
            },
            'extensions': {'type': 'array'},
            'queueMode': {'type': 'string', 'deprecated': True},
        }
    }
    manifest = {
        'wire_struct': 'SettingsWire',
        'excluded_keys_symbol': 'kExcludedPiSettingsKeys',
        'meta_keys': ['$schema'],
        'supported': {
            '$schema': {},
            'defaultModel': {},
            'retry': {
                'wire_struct': 'RetryWire',
                'supported': ['enabled'],
                'excluded': {
                    'maxDelayMs': {
                        'boundary': 'ADR-0013',
                        'reason': 'Deprecated alias',
                    }
                },
                'deferred': {},
            },
        },
        'excluded': {
            'extensions': {'boundary': 'ADR-0008', 'reason': 'No TS extensions'},
            'queueMode': {'boundary': 'ADR-0013', 'reason': 'Deprecated alias'},
        },
        'deferred': {},
    }
    cpp = '''
    struct RetryWire {
      std::optional<bool> enabled{};
    };
    struct SettingsWire {
      std::optional<std::string> defaultModel{};
      std::optional<RetryWire> retry{};
    };
    constexpr std::array<std::string_view, 2> kExcludedPiSettingsKeys = {
        "extensions",
        "queueMode",
    };
    '''
    docs = '''
    | Key | Type |
    | --- | --- |
    | `$schema` | `string` |
    | `defaultModel` | `string` |
    | `retry` | `object` |
    '''
    return schema, manifest, cpp, docs


def _sample_keybindings_fixtures():
    schema = {
        'properties': {
            '$schema': {'type': 'string'},
            'app.interrupt': {'type': 'string'},
            'tui.editor.cursorUp': {'type': 'string'},
            'app.suspend': {'type': 'string'},
        }
    }
    manifest = {
        'supported_keys_symbol': 'kSupportedKeybindings',
        'supported_keys_field': 'id',
        'excluded_keys_symbol': 'kExcludedPiKeybindings',
        'deferred_keys_symbol': 'kDeferredPiKeybindings',
        'meta_keys': ['$schema'],
        'supported': {
            '$schema': {},
            'app.interrupt': {},
            'tui.editor.cursorUp': {},
        },
        'excluded': {},
        'deferred': {
            'app.suspend': {'issue': '#28', 'reason': 'Planned'},
        },
    }
    cpp = '''
    constexpr std::array<KeybindingSpec, 2> kSupportedKeybindings = {{
        {.id = "app.interrupt", .description = "Cancel {active}", .default_keys = {"escape", ""}},
        {.id = "tui.editor.cursorUp", .description = "Move up", .default_keys = {"up", ""}},
    }};
    constexpr std::array<std::string_view, 0> kExcludedPiKeybindings = {};
    constexpr std::array<std::string_view, 1> kDeferredPiKeybindings = {
        "app.suspend",
    };
    '''
    docs = '''
    | Action | Default |
    | --- | --- |
    | `$schema` | — |
    | `app.interrupt` | `escape` |
    | `tui.editor.cursorUp` | `up` |
    '''
    return schema, manifest, cpp, docs


def _sample_theme_fixtures():
    schema = {
        'properties': {
            '$schema': {'type': 'string'},
            'name': {'type': 'string'},
            'colors': {
                'type': 'object',
                'properties': {
                    'accent': {'type': 'string'},
                    'text': {'type': 'string'},
                },
            },
            'export': {
                'type': 'object',
                'properties': {
                    'pageBg': {'type': 'string'},
                },
            },
        }
    }
    manifest = {
        'wire_struct': 'ThemeWire',
        'excluded_keys_symbol': 'kExcludedPiThemeKeys',
        'deferred_keys_symbol': 'kDeferredPiThemeKeys',
        'meta_keys': ['$schema'],
        'supported': {
            '$schema': {},
            'name': {},
            'colors': {
                'wire_struct': 'ThemeColorsWire',
                'document_keys': True,
                'supported': ['accent', 'text'],
                'excluded': {},
                'deferred': {},
            },
        },
        'excluded': {},
        'deferred': {
            'export': {'issue': '#28', 'reason': 'HTML export colors deferred'},
        },
    }
    cpp = '''
    struct ThemeColorsWire {
      std::optional<ColorValueWire> accent{};
      std::optional<ColorValueWire> text{};
    };
    struct ThemeWire {
      std::optional<std::string> name{};
      std::optional<ThemeColorsWire> colors{};
    };
    constexpr std::array<std::string_view, 0> kExcludedPiThemeKeys = {};
    constexpr std::array<std::string_view, 1> kDeferredPiThemeKeys = {
        "export",
    };
    '''
    docs = '''
    | Key | Type |
    | --- | --- |
    | `$schema` | `string` |
    | `name` | `string` |
    | `colors` | `object` |

    | Token | Role |
    | --- | --- |
    | `accent` | Primary accent |
    | `text` | Default text |
    '''
    return schema, manifest, cpp, docs


class PiParityCheckerTest(unittest.TestCase):
    def test_valid_fixture_passes(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        self.assertEqual(check_schema_parity(schema, manifest, cpp, docs), [])

    def test_unclassified_upstream_key_fails_closed(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        schema['properties']['brandNewUpstreamKey'] = {'type': 'boolean'}
        errors = check_schema_parity(schema, manifest, cpp, docs)
        self.assertTrue(any('brandNewUpstreamKey' in e for e in errors), errors)

    def test_overlap_between_supported_and_excluded_fails(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        manifest['excluded']['defaultModel'] = {'boundary': 'ADR-0008', 'reason': 'dup'}
        errors = check_schema_parity(schema, manifest, cpp, docs)
        self.assertTrue(any('both supported and excluded' in e for e in errors), errors)

    def test_deprecated_upstream_key_cannot_be_supported(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        manifest['supported']['queueMode'] = {}
        del manifest['excluded']['queueMode']
        cpp = cpp.replace('"queueMode",', '')
        cpp = cpp.replace('std::optional<RetryWire> retry{};',
                          'std::optional<RetryWire> retry{};\nstd::optional<std::string> queueMode{};')
        docs += '| `queueMode` | `string` |\n'
        errors = check_schema_parity(schema, manifest, cpp, docs)
        self.assertTrue(any('deprecated' in e and 'queueMode' in e for e in errors), errors)

    def test_wire_struct_drift_is_caught(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        cpp_missing = cpp.replace('std::optional<std::string> defaultModel{};', '')
        errors = check_schema_parity(schema, manifest, cpp_missing, docs)
        self.assertTrue(any('missing supported fields' in e and 'defaultModel' in e for e in errors), errors)

    def test_nested_wire_struct_drift_is_caught(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        cpp_extra = cpp.replace('std::optional<bool> enabled{};',
                                'std::optional<bool> enabled{};\nstd::optional<double> phantom{};')
        errors = check_schema_parity(schema, manifest, cpp_extra, docs)
        self.assertTrue(any('RetryWire' in e and 'phantom' in e for e in errors), errors)

    def test_excluded_table_drift_is_caught(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        cpp_missing_ex = cpp.replace('"extensions",', '')
        errors = check_schema_parity(schema, manifest, cpp_missing_ex, docs)
        self.assertTrue(any('kExcludedPiSettingsKeys' in e and 'extensions' in e for e in errors), errors)

    def test_docs_drift_is_caught(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        docs_missing = docs.replace('| `retry` | `object` |', '')
        errors = check_schema_parity(schema, manifest, cpp, docs_missing)
        self.assertTrue(any('reference doc missing' in e and 'retry' in e for e in errors), errors)

    def test_deferred_requires_issue(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        schema['properties']['futureFlag'] = {'type': 'boolean'}
        manifest['deferred']['futureFlag'] = {}
        errors = check_schema_parity(schema, manifest, cpp, docs)
        self.assertTrue(any('deferred key' in e and 'issue' in e for e in errors), errors)

    def test_keybindings_table_and_deferred_parity(self):
        schema, manifest, cpp, docs = _sample_keybindings_fixtures()
        self.assertEqual(check_schema_parity(schema, manifest, cpp, docs, scope='keybindings'), [])

        cpp_missing_supported = cpp.replace(
            '{.id = "tui.editor.cursorUp", .description = "Move up", .default_keys = {"up", ""}},',
            '',
        )
        errors = check_schema_parity(schema, manifest, cpp_missing_supported, docs, scope='keybindings')
        self.assertTrue(any('kSupportedKeybindings' in e and 'tui.editor.cursorUp' in e for e in errors), errors)

        cpp_missing_deferred = cpp.replace('"app.suspend",', '')
        errors = check_schema_parity(schema, manifest, cpp_missing_deferred, docs, scope='keybindings')
        self.assertTrue(any('kDeferredPiKeybindings' in e and 'app.suspend' in e for e in errors), errors)

    def test_theme_nested_document_keys_parity(self):
        schema, manifest, cpp, docs = _sample_theme_fixtures()
        self.assertEqual(check_schema_parity(schema, manifest, cpp, docs, scope='theme'), [])

        docs_missing_token = docs.replace('| `accent` | Primary accent |', '')
        errors = check_schema_parity(schema, manifest, cpp, docs_missing_token, scope='theme')
        self.assertTrue(any('reference doc missing' in e and 'accent' in e for e in errors), errors)

        docs_extra_token = docs + '| `phantomToken` | Bogus |\n'
        errors = check_schema_parity(schema, manifest, cpp, docs_extra_token, scope='theme')
        self.assertTrue(any('reference doc lists keys not in manifest' in e and 'phantomToken' in e for e in errors), errors)

    def test_extractors(self):
        _, _, cpp, docs = _sample_fixtures()
        self.assertEqual(extract_cpp_struct_fields(cpp, 'SettingsWire'), {'defaultModel', 'retry'})
        self.assertEqual(extract_cpp_string_array(cpp, 'kExcludedPiSettingsKeys'), {'extensions', 'queueMode'})
        self.assertEqual(extract_documented_keys(docs), {'$schema', 'defaultModel', 'retry'})

        _, _, kb_cpp, _ = _sample_keybindings_fixtures()
        self.assertEqual(
            extract_cpp_record_field_strings(kb_cpp, 'kSupportedKeybindings', 'id'),
            {'app.interrupt', 'tui.editor.cursorUp'},
        )
        self.assertEqual(extract_cpp_string_array(kb_cpp, 'kExcludedPiKeybindings'), set())
        self.assertEqual(extract_cpp_string_array(kb_cpp, 'kDeferredPiKeybindings'), {'app.suspend'})

    def test_nested_excluded_table_drift_is_caught(self):
        schema, manifest, cpp, docs = _sample_fixtures()
        manifest['supported']['retry']['excluded_keys_symbol'] = 'kExcludedPiRetryKeys'
        cpp_with_nested_ex = cpp + '\nconstexpr std::array<std::string_view, 1> kExcludedPiRetryKeys = {"maxDelayMs"};\n'
        self.assertEqual(check_schema_parity(schema, manifest, cpp_with_nested_ex, docs), [])

        cpp_missing_nested_ex = cpp + '\nconstexpr std::array<std::string_view, 0> kExcludedPiRetryKeys = {};\n'
        errors = check_schema_parity(schema, manifest, cpp_missing_nested_ex, docs)
        self.assertTrue(any('kExcludedPiRetryKeys' in e and 'maxDelayMs' in e for e in errors), errors)

    def test_live_repository_passes(self):
        self.assertEqual(check_repo(), [])


if __name__ == '__main__':
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(PiParityCheckerTest)
    result = unittest.TextTestRunner(verbosity=1).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
