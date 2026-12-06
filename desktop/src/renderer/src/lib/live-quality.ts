interface QualityLevel {
  height: number
  frameRate: number
}

export function selectLiveLevel(
  levels: QualityLevel[], current: number, dimension: 'height' | 'frameRate', value: number
): number {
  if (value === -1) return -1
  const other = dimension === 'height' ? 'frameRate' : 'height'
  const candidates = levels.map((level, index) => ({ level, index }))
    .filter(({ level }) => level[dimension] === value)
  const retained = candidates.find(({ level }) => level[other] === levels[current]?.[other])
  return retained?.index ?? candidates.sort((a, b) => a.level[other] - b.level[other])[0]?.index ?? -1
}
