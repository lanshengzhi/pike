#!/usr/bin/env python3
"""Unit tests for scripts/check_pi_parity.py."""
import copy
import sys
import unittest

from check_pi_parity import (
    check_repo,
    check_schema_parity,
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

    def test_extractors(self):
        _, _, cpp, docs = _sample_fixtures()
        self.assertEqual(extract_cpp_struct_fields(cpp, 'SettingsWire'), {'defaultModel', 'retry'})
        self.assertEqual(extract_cpp_string_array(cpp, 'kExcludedPiSettingsKeys'), {'extensions', 'queueMode'})
        self.assertEqual(extract_documented_keys(docs), {'$schema', 'defaultModel', 'retry'})

    def test_live_repository_passes(self):
        self.assertEqual(check_repo(), [])


if __name__ == '__main__':
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(PiParityCheckerTest)
    result = unittest.TextTestRunner(verbosity=1).run(suite)
    sys.exit(0 if result.wasSuccessful() else 1)
