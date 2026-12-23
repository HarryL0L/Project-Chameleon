// Answers new issues with fixed rules: asks for what a bug report lacks and
// links the FAQ answers a question touches. Run by .github/workflows/triage.yml
// through actions/github-script; nothing here runs the issue's text.

const FAQ = 'https://github.com/HarryL0L/Project-Chameleon/blob/main/docs/FAQ.md'
const MARK = '<!-- chameleon-triage -->'

// [anchor of the FAQ heading, short title, words that bring it up]
const TOPICS = [
  ['does-it-run-on-my-phone', 'what a phone needs', /\b(armv7|arm32|32[- ]?bit|android [4-9](?![0-9]))\b/i],
  ['which-gpus-work', 'which GPUs work', /\b(adreno|mali|xclipse|exynos|powervr|snapdragon|dimensity|mediatek|tensor)\b/i],
  ['do-i-need-root-does-root-help', 'root', /\b(root(ed)?|magisk|kernelsu)\b/i],
  ['does-it-work-in-proot-chroot-or-a-glibc-distro-debian-ubuntu-arch', 'proot, chroot and glibc distros',
    /\b(proot|chroot|glibc|debian|ubuntu|arch ?linux|fedora|distro)\b/i],
  ['where-do-i-get-kde-startplasma-wayland-or-kwin_wayland-isnt-found', 'where KDE comes from',
    /(startplasma-wayland|kwin_wayland): (command )?not found|kwin-x11|install (kde|plasma)|kde packages/i],
  ['how-is-this-different-from-termuxx11', 'Termux:X11', /termux[:-]x11/i],
  ['does-gnome-xfce-sway-hyprland-weston-or-cosmic-work', 'other desktops',
    /\b(gnome|xfce|sway|hyprland|weston|cosmic|mutter|wlroots|lxqt)\b/i],
  ['desktop-opengl-apps-run-slowly-or-say-llvmpipe', 'desktop OpenGL', /\b(llvmpipe|zink|glxgears|desktop opengl)\b/i],
  ['chromium-brave-or-an-electron-app-is-blank-or-flickers-on-a-qualcomm-phone', 'Chromium and Electron on Qualcomm',
    /\b(chrom(e|ium)|brave|electron|vesktop)\b/i],
  ['chromium-with---use-anglevulkan-falls-back-to-software-drawing', 'Chromium on Vulkan', /use-angle=vulkan/i],
  ['can-i-use-my-own-gpu-driver-turnip-panvk', 'your own GPU driver', /\b(turnip|panvk|adrenotools)\b/i],
  ['games-wine-box64-steam', 'games, Wine, Box64', /\b(games?|wine|box64|box86|proton|steam|winlator|fex)\b/i],
  ['is-there-a-pacman-package', 'pacman', /\bpacman\b/i],
]

// The form's answers, by label: "### Label\n\nanswer".
function sections(body) {
  const out = {}
  const parts = ('\n' + (body || '')).split(/\n### /)
  for (const part of parts.slice(1)) {
    const nl = part.indexOf('\n')
    const label = (nl < 0 ? part : part.slice(0, nl)).trim()
    const text = nl < 0 ? '' : part.slice(nl + 1).trim()
    out[label] = text === '_No response_' ? '' : text
  }
  return out
}

function missing(s) {
  const want = []
  if (!/\d+\.\d+/.test(s['Chameleon version'] || ''))
    want.push('the Chameleon version: in Termux, `dpkg -s chameleon | grep Version`')
  if (!/probe: == done/.test(s['Output of chameleon --probe'] || ''))
    want.push('everything `chameleon --probe` prints, up to its last line (`probe: == done in ...`)')
  const log = s['Debug log'] || ''
  if (!/github\.com\/(user-attachments|[^/\s]+\/[^/\s]+\/files)\/|chameleon:/.test(log))
    want.push('the log file: start the session with `chameleon --debug-log` in front, make the problem happen, ' +
      'end the session, then attach the file Termux names (drag it into the issue)')
  return want
}

function topics(text) {
  return TOPICS.filter(t => t[2].test(text)).map(t => `- [${t[1]}](${FAQ}#${t[0]})`)
}

// What the bot says, or null for nothing. kind: 'bug', 'question' or 'other'.
function reply(title, body) {
  const s = sections(body)
  const kind = 'What happens' in s ? 'bug' : 'Your question' in s ? 'question' : 'other'
  // Only what the person wrote in their own words: the phone and GPU fields
  // would bring up the GPU answer on every report.
  const said = [title, s['Your question'], s['What happens'], s['What you started']].join('\n')
  const lines = []
  let want = []
  if (kind === 'bug') {
    want = missing(s)
    if (want.length)
      lines.push('To find out what goes wrong, this report still needs:', '', ...want.map(w => '- ' + w))
  } else if (kind === 'other') {
    lines.push('Please use one of the issue forms ("It doesn\'t work" or "Question"): they ask for what is ' +
      'needed to answer. You can edit this issue and add the same details instead.')
  }
  const faq = topics(kind === 'other' ? title + '\n' + body : said)
  if (faq.length) {
    if (lines.length) lines.push('')
    lines.push('These answers in the FAQ may help:', '', ...faq)
  }
  return { kind, complete: kind !== 'bug' || !want.length,
    text: lines.length ? lines.join('\n') + '\n\n<sub>An automatic reply; a person reads every issue too.</sub>' : null }
}

async function run({ github, context }) {
  const issue = context.payload.issue
  if (!issue || issue.pull_request) return
  if (['OWNER', 'MEMBER', 'COLLABORATOR'].includes(issue.author_association)) return
  const where = { owner: context.repo.owner, repo: context.repo.repo, issue_number: issue.number }
  const r = reply(issue.title || '', issue.body || '')
  const labels = issue.labels.map(l => l.name)

  if (context.payload.action === 'opened' && r.kind !== 'other')
    await github.rest.issues.addLabels({ ...where, labels: [r.kind === 'bug' ? 'bug' : 'question'] })
  if (!r.complete && !labels.includes('needs info'))
    await github.rest.issues.addLabels({ ...where, labels: ['needs info'] })
  if (r.complete && labels.includes('needs info'))
    await github.rest.issues.removeLabel({ ...where, name: 'needs info' })

  const comments = await github.paginate(github.rest.issues.listComments, where)
  const mine = comments.find(c => c.user && c.user.type === 'Bot' && (c.body || '').includes(MARK))
  if (mine) {
    // On an edit, keep the one reply current; once nothing is missing, say so in it.
    const text = r.text || (r.kind === 'bug' ? 'Thanks, that has everything the report needs.' : null)
    if (text && mine.body !== MARK + '\n' + text)
      await github.rest.issues.updateComment({ owner: where.owner, repo: where.repo, comment_id: mine.id,
        body: MARK + '\n' + text })
  } else if (r.text && context.payload.action === 'opened') {
    await github.rest.issues.createComment({ ...where, body: MARK + '\n' + r.text })
  }
}

module.exports = { run, reply, sections, TOPICS }
