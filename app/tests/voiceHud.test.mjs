import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import test from 'node:test'

import { defaultConfig, defaultVoiceHudSettings, normalizeConfig, voiceHudIntegers, voiceHudLimits } from '../src/lib/model.ts'
import { validateConfig } from '../src/lib/validation.ts'

const schema = JSON.parse(readFileSync(new URL('../../config/vectorxr.schema.json', import.meta.url), 'utf8'))

test('voice names are off in new and older configs', () => {
  const config = defaultConfig()
  assert.equal(config.core.voiceHud.enabled, false)
  delete config.core.voiceHud
  assert.deepEqual(normalizeConfig(config).core.voiceHud, defaultVoiceHudSettings())
})

test('voice name settings survive loading, and values out of range are limited', () => {
  const config = defaultConfig()
  const chosen = { enabled: true, horizontalDegrees: 12, verticalDegrees: -3, sizeDegrees: 30, distanceMeters: 2, opacity: 40, holdSeconds: 1.5, showSelf: true, sample: true, srsPort: 4351 }
  config.core.voiceHud = { ...chosen }
  assert.deepEqual(normalizeConfig(config).core.voiceHud, chosen)
  config.core.voiceHud = { ...chosen, opacity: 140, sizeDegrees: 1, srsPort: 'x', enabled: 'yes' }
  assert.deepEqual(normalizeConfig(config).core.voiceHud, { ...chosen, opacity: 100, sizeDegrees: 6, srsPort: 4350, enabled: false })
})

test('voice name limits match the schema and are validated', () => {
  const { properties } = schema.$defs.voiceHudSettings
  const defaults = defaultVoiceHudSettings()
  assert.deepEqual(Object.keys(properties).sort(), Object.keys(defaults).sort())
  for (const [key, value] of Object.entries(defaults)) assert.equal(properties[key].default, value, key)
  for (const [key, { min, max }] of Object.entries(voiceHudLimits)) {
    assert.deepEqual([properties[key].minimum, properties[key].maximum], [min, max], key)
    assert.equal(properties[key].type, voiceHudIntegers.includes(key) ? 'integer' : 'number', key)
    for (const [value, errors] of [[min, 0], [max, 0], [min - 1, 1], [max + 1, 1]]) {
      const config = defaultConfig()
      config.core.voiceHud[key] = value
      assert.equal(validateConfig(config).length, errors, `${key} = ${value}`)
    }
  }
})
