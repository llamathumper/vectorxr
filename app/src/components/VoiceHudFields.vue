<script setup lang="ts">
import { t, type MessageKey } from '../i18n/index.ts'
import { voiceHudLimits, type VoiceHudNumber, type VoiceHudSettings } from '../lib/model'

defineProps<{ settings: VoiceHudSettings }>()

const sliders: { key: VoiceHudNumber; labelKey: MessageKey; show: (value: number) => string }[] = [
  { key: 'horizontalDegrees', labelKey: 'osd.position.horizontal', show: (value) => `${value}°` },
  { key: 'verticalDegrees', labelKey: 'osd.position.vertical', show: (value) => `${value}°` },
  { key: 'sizeDegrees', labelKey: 'osd.position.size', show: (value) => `${value}°` },
  { key: 'distanceMeters', labelKey: 'osd.position.distance', show: (value) => `${value.toFixed(1)} m` },
  { key: 'opacity', labelKey: 'osd.appearance.opacity', show: (value) => `${value}%` },
  { key: 'holdSeconds', labelKey: 'osd.voice.hold', show: (value) => `${value.toFixed(1)} s` },
]
</script>

<template>
  <article class="surface-panel rounded-[1.25rem] border p-5 shadow-panel backdrop-blur">
    <div class="flex flex-wrap items-start justify-between gap-4">
      <div>
        <h3 class="text-lg font-semibold">{{ t('osd.voice.heading') }}</h3>
        <p class="mt-1 max-w-3xl text-sm leading-6 text-muted">{{ t('osd.voice.intro') }}</p>
      </div>
      <label class="pill-toggle inline-flex items-center gap-3 rounded-full px-4 py-2 text-sm font-medium">
        <input v-model="settings.enabled" type="checkbox" class="h-4 w-4 accent-depthxr-copper" />
        {{ settings.enabled ? t('osd.voice.toggleOn') : t('osd.voice.toggleOff') }}
      </label>
    </div>
    <div class="mt-4 space-y-4 border-t pt-4" :class="{ 'opacity-60': !settings.enabled }" :inert="!settings.enabled || undefined" style="border-color: var(--app-border)">
      <div class="grid gap-x-8 gap-y-3 sm:grid-cols-2">
        <label v-for="slider in sliders" :key="slider.key" class="block text-[13px]">
          <span class="flex justify-between gap-3">{{ t(slider.labelKey) }} <output class="tabular-nums text-muted">{{ slider.show(settings[slider.key]) }}</output></span>
          <input v-model.number="settings[slider.key]" class="mt-2 h-2 w-full cursor-pointer accent-depthxr-copper" type="range" :min="voiceHudLimits[slider.key].min" :max="voiceHudLimits[slider.key].max" :step="voiceHudLimits[slider.key].step" />
        </label>
      </div>
      <div class="flex flex-wrap gap-x-8 gap-y-2">
        <label class="flex items-center gap-2.5 text-sm"><input v-model="settings.showSelf" type="checkbox" class="accent-depthxr-copper" />{{ t('osd.voice.showSelf') }}</label>
        <label class="flex items-center gap-2.5 text-sm"><input v-model="settings.sample" type="checkbox" class="accent-depthxr-copper" />{{ t('osd.voice.sample') }}</label>
      </div>
      <p v-if="settings.enabled && settings.sample" role="status" class="chip-warning rounded-[0.75rem] px-3 py-2 text-xs">{{ t('osd.voice.sampleNotice') }}</p>
      <p class="text-xs leading-5 text-muted">{{ t('osd.voice.requirement') }}</p>
    </div>
  </article>
</template>
