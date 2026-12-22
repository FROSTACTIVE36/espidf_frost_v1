"use strict";
/* The web app's repository, read from GitHub without signing in, and the Android app's, read by the console with Git. GitHub allows 60 reads an hour, so the tabs share one copy for 10 minutes. */
const REPO = "frost-active/Frost-Web-App-new-Design-";
const GITHUB_CACHE = "frost.app.github", GITHUB_KEEP_MS = 10 * 60 * 1000;

async function githubGet(path) {
  const r = await fetch(`https://api.github.com/repos/${REPO}${path}`);
  if (r.status === 403 || r.status === 429) throw new Error("GitHub allows no more reads for now. Try again in an hour.");
  if (!r.ok) throw new Error(`GitHub answered ${r.status}.`);
  return r.json();
}

async function versionNumber(app, sha) {
  const file = { Web: "package.json", Android: "android/app/build.gradle.kts" }[app];
  if (!file) return undefined;
  const r = await fetch(`https://raw.githubusercontent.com/${REPO}/${sha}/${file}`);
  if (!r.ok) return undefined;
  const text = await r.text();
  return app === "Web" ? JSON.parse(text).version : text.match(/versionName\s*=\s*"([^"]+)"/)?.[1];
}

/** cancelled, skipped and still running checks count as neither passed nor failed. */
function checkResult(runs) {
  const failed = runs.filter((c) => ["failure", "timed_out", "startup_failure"].includes(c.conclusion)).length, passed = runs.filter((c) => c.conclusion === "success").length;
  return { total: runs.length, failed, passed };
}

/** The Android app's own repository: { repo, version, commits, problem }, all empty when the console knows of none. */
async function readAndroid(again) {
  const a = await getJson("/api/app/android" + (again ? "?again=1" : "")).catch((error) => ({ repo: "unknown", error: error.message }));
  if (!a.repo) return { commits: [] };
  if (a.error) return { repo: a, commits: [], problem: `Could not read the Android app's repository: ${a.error}. It is private, so Git on this PC must be signed in to GitHub with access to it.` };
  return { repo: a, commits: a.commits, version: { app: "Android", name: "Main branch", own: true, url: a.url, branch: "main", sha: a.sha, date: a.commits[0]?.date, state: "On main", version: a.version, checks: checkResult([]) } };
}

async function readRepository(again) {
  const androidRead = readAndroid(again);
  const [main, pulls] = await Promise.all([githubGet("/commits?sha=main&per_page=100"), githubGet("/pulls?state=open&per_page=50")]);
  const commit = (c, where) => ({ sha: c.sha, url: c.html_url, date: c.commit.author.date, by: c.commit.author.name, text: c.commit.message.split("\n")[0], where,
    claude: c.commit.author.name === "Claude" || /co-authored-by:.*claude/i.test(c.commit.message) });
  const versions = [{ app: "Web", name: "Main branch", url: `https://github.com/${REPO}`, branch: "main", sha: main[0].sha, date: main[0].commit.committer.date, state: "On main" }];
  const commits = main.map((c) => commit(c, "main"));
  versions.push(...await Promise.all(pulls.map(async (p) => {
    const own = await githubGet(`/pulls/${p.number}/commits?per_page=100`);
    commits.push(...own.map((c) => commit(c, `pull request ${p.number}`)));
    const under = pulls.find((q) => q.head.ref === p.base.ref);
    return { app: /android/i.test(p.title) ? "Android" : /iphone|\bios\b/i.test(p.title) ? "iPhone" : "Web", name: `Pull request ${p.number}: ${p.title}`, number: p.number, url: p.html_url,
      branch: p.head.ref, sha: p.head.sha, date: own.at(-1)?.commit.committer.date ?? p.updated_at, draft: p.draft,
      state: p.draft ? "Draft pull request" : under ? `Pull request on top of pull request ${under.number}` : "Pull request, waiting to be merged" };
  })));
  await Promise.all(versions.map(async (v) => {
    [v.version, v.checks] = await Promise.all([versionNumber(v.app, v.sha).catch(() => undefined), githubGet(`/commits/${v.sha}/check-runs?per_page=100`).then((j) => checkResult(j.check_runs))]);
  }));
  const android = await androidRead;
  if (android.repo) for (const v of versions) if (v.app === "Android") { v.earlier = true; v.state += ". An earlier Android app, not the one in the Android repository"; }
  if (android.version) versions.push(android.version);
  commits.push(...android.commits);
  const seen = new Set();   // a pull request on top of another one can list the same commits
  return { at: Date.now(), problem: android.problem, androidUrl: android.repo?.url, versions, commits: commits.filter((c) => !seen.has(c.sha) && seen.add(c.sha)).sort((a, b) => new Date(b.date) - new Date(a.date)) };
}

/** Resolves with { data, error }: error can come with an older copy, or with data null. */
async function repository(again) {
  let stored = null;
  try { stored = JSON.parse(sessionStorage.getItem(GITHUB_CACHE)); } catch { /* read it again */ }
  if (stored && !again && Date.now() - stored.at < GITHUB_KEEP_MS) return { data: stored, error: stored.problem };
  try {
    const data = await readRepository(again);
    sessionStorage.setItem(GITHUB_CACHE, JSON.stringify(data));
    return { data, error: data.problem };
  } catch (error) {
    return { data: stored, error: "Could not read the app's repository. " + (error instanceof TypeError ? "This PC cannot reach GitHub." : error.message) };
  }
}
const readAtText = (data) => (data ? `Read from GitHub at ${new Date(data.at).toLocaleTimeString([], { timeStyle: "short" })}.` : "");

/** Is this version in the simulator? { text, state: "same" | "older" | "no" } */
function simulatorCopy(version) {
  const client = version.app === "Web" && Object.values(APP_CLIENTS).find((c) => c.branch === version.branch);
  if (!client) return { state: "no", text: version.app === "Web" ? "No" : "Not possible yet" };
  return version.sha.startsWith(client.commit) ? { state: "same", text: "Yes, this version" } : { state: "older", text: `An older copy, from ${client.date} (${client.commit})` };
}
