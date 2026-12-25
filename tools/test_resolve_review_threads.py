"""Tests for .github/workflows/resolve-review-threads.yml.

Stdlib-only Python + Node harness: validates the workflow's static security
and trigger wiring, extracts the inline github-script body verbatim, and runs
it in Node against mocked GitHub REST/GraphQL APIs. No network access.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import tempfile
import unittest
from pathlib import Path

WORKFLOW = Path(__file__).resolve().parent.parent / ".github/workflows/resolve-review-threads.yml"
AGENTS = Path(__file__).resolve().parent.parent / "AGENTS.md"


def _extract_script(workflow_text: str) -> str:
    """Extract the `script: |` block from the workflow YAML without PyYAML."""
    lines = workflow_text.splitlines()
    start = None
    for idx, line in enumerate(lines):
        if re.match(r"^\s*script:\s*\|\s*$", line):
            start = idx + 1
            break
    if start is None:
        raise AssertionError("Could not find `script: |` block in workflow")

    body_lines: list[str] = []
    indent: int | None = None
    for line in lines[start:]:
        if line.strip() == "":
            body_lines.append("")
            continue
        leading = len(line) - len(line.lstrip(" "))
        if indent is None:
            indent = leading
        if leading < indent:
            break
        body_lines.append(line[indent:])
    return "\n".join(body_lines)


def _run_workflow_script(scenario: dict) -> dict:
    """Execute the real inline workflow script in Node with mocked APIs."""
    script_body = _extract_script(WORKFLOW.read_text())
    harness = r"""
const fs = require('fs');
const scenario = JSON.parse(fs.readFileSync(0, 'utf8'));
const logs = { info: [], warning: [] };
const resolvedThreadIds = [];
const createdComments = [];
const updatedComments = [];
const getCommitCalls = [];

const core = {
  info: (msg) => logs.info.push(String(msg)),
  warning: (msg) => logs.warning.push(String(msg)),
};

const context = {
  repo: { owner: scenario.owner || 'dxrgrabowski', repo: scenario.repo || 'CellEvoX' },
};

const commits = scenario.commits || [];
const commitsTotalCount = scenario.commitsTotalCount ?? commits.length;
const commitFiles = scenario.commitFiles || {};
const commitParents = scenario.commitParents || {};
const getCommitErrorShas = new Set(scenario.getCommitErrorShas || []);
const threads = scenario.threads || [];
const issueComments = scenario.issueComments || [];
const resolveErrorIds = new Set(scenario.resolveErrorIds || []);
const failOnGraphql = Boolean(scenario.failOnGraphql);
const dropThreadCommentsPage2 = Boolean(scenario.dropThreadCommentsPage2);
const livePrOverride = scenario.livePrOverride || null;
const liveThreadCommentAppend = scenario.liveThreadCommentAppend || {};

const initialPr = scenario.pr || {
  draft: false,
  head: {
    sha: commits[commits.length - 1] || 'aaaaaaa111111111111111111111111111111111',
    repo: { full_name: `${context.repo.owner}/${context.repo.repo}` },
  },
};

const github = {
  rest: {
    pulls: {
      get: async () => ({
        data: initialPr,
      }),
    },
    repos: {
      getCommit: async ({ ref, per_page = 100, page = 1 }) => {
        getCommitCalls.push({ ref, per_page, page });
        if (getCommitErrorShas.has(ref)) {
          throw new Error(`simulated 502 for commit ${ref}`);
        }
        const all = commitFiles[ref] || [];
        const parents = commitParents[ref] || [{ sha: '0'.repeat(40) }];
        const start = (page - 1) * per_page;
        return { data: { parents, files: all.slice(start, start + per_page) } };
      },
    },
    issues: {
      listComments: async () => ({ data: issueComments }),
      createComment: async ({ body }) => {
        createdComments.push(body);
        return { data: { id: 9001 } };
      },
      updateComment: async ({ comment_id, body }) => {
        updatedComments.push({ comment_id, body });
        return { data: { id: comment_id } };
      },
    },
  },
  paginate: async (fn, params) => {
    const res = await fn(params);
    return res.data;
  },
  graphql: async (query, vars) => {
    if (failOnGraphql) {
      throw new Error('simulated GraphQL outage');
    }
    if (query.includes('resolveReviewThread')) {
      if (resolveErrorIds.has(vars.id)) {
        throw new Error(`cannot resolve ${vars.id}`);
      }
      resolvedThreadIds.push(vars.id);
      return { resolveReviewThread: { thread: { isResolved: true } } };
    }
    if (query.includes('commits(first: 100')) {
      const start = vars.cursor ? Number(vars.cursor) : 0;
      const pageSize = 100;
      const slice = commits.slice(start, start + pageSize);
      const next = start + pageSize < commits.length ? String(start + pageSize) : null;
      return {
        repository: {
          pullRequest: {
            commits: {
              totalCount: commitsTotalCount,
              pageInfo: { hasNextPage: next !== null, endCursor: next },
              nodes: slice.map((oid) => ({ commit: { oid } })),
            },
          },
        },
      };
    }
    if (query.includes('reviewThreads(first: 100')) {
      const start = vars.cursor ? Number(vars.cursor) : 0;
      const pageSize = 100;
      const slice = threads.slice(start, start + pageSize).map((t) => {
        const allComments = t.comments || [];
        const firstPage = allComments.slice(0, 100);
        const hasMore = allComments.length > 100;
        return {
          id: t.id,
          isResolved: Boolean(t.isResolved),
          path: t.path,
          comments: {
            pageInfo: {
              hasNextPage: hasMore,
              endCursor: hasMore ? '100' : null,
            },
            nodes: firstPage,
          },
        };
      });
      const next = start + pageSize < threads.length ? String(start + pageSize) : null;
      return {
        repository: {
          pullRequest: {
            reviewThreads: {
              pageInfo: { hasNextPage: next !== null, endCursor: next },
              nodes: slice,
            },
          },
        },
      };
    }
    if (query.includes('headRefOid')) {
      const thread = threads.find((t) => t.id === vars.id);
      const baseComments = thread ? [...(thread.comments || [])] : [];
      const extra = liveThreadCommentAppend[vars.id] || [];
      const allComments = [...baseComments, ...extra];
      const firstPage = allComments.slice(0, 100);
      const hasMore = allComments.length > 100;
      const livePr = livePrOverride || {
        isDraft: Boolean(initialPr.draft),
        headRefOid: initialPr.head.sha,
      };
      return {
        repository: {
          pullRequest: livePr,
        },
        node: thread ? {
          isResolved: Boolean(thread.isResolved),
          comments: {
            pageInfo: {
              hasNextPage: hasMore,
              endCursor: hasMore ? '100' : null,
            },
            nodes: firstPage,
          },
        } : null,
      };
    }
    if (query.includes('PullRequestReviewThread')) {
      if (dropThreadCommentsPage2) {
        return { node: null };
      }
      const thread = threads.find((t) => t.id === vars.id);
      const baseComments = thread ? [...(thread.comments || [])] : [];
      const extra = liveThreadCommentAppend[vars.id] || [];
      const allComments = [...baseComments, ...extra];
      const start = vars.cursor ? Number(vars.cursor) : 0;
      const pageSize = 100;
      const slice = allComments.slice(start, start + pageSize);
      const next = start + pageSize < allComments.length ? String(start + pageSize) : null;
      return {
        node: {
          comments: {
            pageInfo: { hasNextPage: next !== null, endCursor: next },
            nodes: slice,
          },
        },
      };
    }
    throw new Error(`Unexpected GraphQL query: ${query}`);
  },
};

const run = async () => {
  /*__CELLEVOX_WORKFLOW_SCRIPT_BODY__*/
};

run().then(() => {
  process.stdout.write(JSON.stringify({
    logs,
    resolvedThreadIds,
    createdComments,
    updatedComments,
    getCommitCalls,
  }));
}).catch((err) => {
  process.stderr.write(String(err && err.stack || err));
  process.exit(1);
});
""".replace("/*__CELLEVOX_WORKFLOW_SCRIPT_BODY__*/", script_body, 1)

    with tempfile.NamedTemporaryFile("w", suffix=".js", delete=True) as tmp:
        tmp.write(harness)
        tmp.flush()
        proc = subprocess.run(
            ["node", tmp.name],
            input=json.dumps(scenario),
            env={
                **os.environ,
                "PR_NUMBER": "73",
            },
            capture_output=True,
            text=True,
            check=False,
            timeout=60,
        )
    if proc.returncode != 0:
        raise AssertionError(f"Node execution failed (rc={proc.returncode}):\n{proc.stderr}")
    return json.loads(proc.stdout)


def _bot_comment(body: str, login: str = "coderabbitai[bot]") -> dict:
    return {
        "body": body,
        "authorAssociation": "NONE",
        "author": {"login": login, "__typename": "Bot"},
    }


def _human_comment(
    body: str,
    login: str = "dxrgrabowski",
    association: str = "OWNER",
) -> dict:
    return {
        "body": body,
        "authorAssociation": association,
        "author": {"login": login, "__typename": "User"},
    }


class TestResolveReviewThreadsWorkflow(unittest.TestCase):
    def test_workflow_static_wiring_and_security_invariants(self) -> None:
        text = WORKFLOW.read_text()
        # Triggers cover pushes and review thread replies (without duplicate
        # pull_request_review runs or the dangerous issue_comment trigger).
        self.assertIn("pull_request:", text)
        self.assertIn("pull_request_review_comment:", text)
        self.assertNotIn("pull_request_review:", text)
        self.assertNotIn("issue_comment:", text)
        # Workflow-level permissions are empty; job grants contents: write +
        # pull-requests: write (parsed order-agnostically).
        self.assertRegex(text, r"(?m)^permissions:\s*\{\}\s*$")
        perm_block = re.search(
            r"(?m)^    permissions:\n((?:      (?:#.*|[a-z-]+:\s*\S+)\n)+)",
            text,
        )
        assert perm_block is not None
        job_perms = dict(re.findall(r"^\s+([a-z-]+):\s*(\S+)\s*$", perm_block.group(1), re.M))
        self.assertEqual(job_perms, {"contents": "write", "pull-requests": "write"})
        # Concurrency lives at job level (not top level) so runs skipped by
        # `if:` do not join the group and evict pending legitimate runs.
        self.assertNotRegex(text, r"(?m)^concurrency:")
        self.assertRegex(
            text,
            r"(?m)^    concurrency:\n      group: resolve-review-threads-\$\{\{ github\.event\.pull_request\.number \|\| github\.run_id \}\}\n      cancel-in-progress: false\s*$",
        )
        # Action is pinned to a full 40-char commit SHA, not a mutable major tag.
        self.assertRegex(text, r"actions/github-script@[0-9a-f]{40}\b")
        self.assertNotRegex(text, r"actions/github-script@v\d+")
        # Never checks out PR code.
        self.assertNotIn("actions/checkout", text)
        # Job-level guard filters drafts, forks, bots, non-replies, and untrusted commenters.
        self.assertIn("github.event.pull_request.draft == false", text)
        self.assertIn("github.event.pull_request.head.repo.full_name == github.repository", text)
        self.assertIn("github.event.comment.in_reply_to_id != null", text)
        self.assertIn("author_association", text)
        # Inline JS syntax is valid when wrapped in an async function.
        script_body = _extract_script(text)
        with tempfile.NamedTemporaryFile("w", suffix=".js", delete=True) as tmp:
            tmp.write(f"async function _f() {{\n{script_body}\n}}\n")
            tmp.flush()
            proc = subprocess.run(
                ["node", "--check", tmp.name],
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(proc.returncode, 0, proc.stderr)

    def test_agents_md_matches_workflow_contract(self) -> None:
        agents = re.sub(r"\s+", " ", AGENTS.read_text())
        self.assertIn("bot-authored threads", agents)
        self.assertIn("`Not applicable` and `Deferred` closures have no fix commit", agents)
        self.assertIn("latest disposition marker", agents)
        self.assertIn("non-merge commit", agents)
        self.assertIn("reopened by hand is not re-closed for the same commit", agents)

    def test_resolves_valid_citations_renames_backticks_and_markdown_links(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        sha2 = "1234567222222222222222222222222222222222"
        sha3 = "9876543333333333333333333333333333333333"
        sha4 = "fedcba9444444444444444444444444444444444"
        res = _run_workflow_script({
            "commits": [sha1, sha2, sha3, sha4],
            "commitFiles": {
                sha1: [{"filename": "src/a.cpp"}],
                sha2: [{"filename": "src/new_b.cpp", "previous_filename": "src/old_b.cpp"}],
                sha3: [{"filename": "src/c.cpp"}],
                sha4: [{"filename": "src/d.cpp"}],
            },
            "threads": [
                {
                    "id": "T1",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding on a.cpp"),
                        _human_comment("Fixed in abcdef1111"),
                    ],
                },
                {
                    "id": "T2",
                    "path": "src/old_b.cpp",
                    "comments": [
                        _bot_comment("Finding on renamed file"),
                        _human_comment("Addressed in commit `1234567`."),
                    ],
                },
                {
                    "id": "T3",
                    "path": "src/c.cpp",
                    "comments": [
                        _bot_comment("Finding on c.cpp"),
                        _human_comment("Deferred to #99"),
                        _human_comment("Fixed in 9876543: actually fixed it now."),
                    ],
                },
                {
                    "id": "T4",
                    "path": "src/d.cpp",
                    "comments": [
                        _bot_comment("Finding on d.cpp"),
                        _human_comment("Fixed in [`fedcba9`](https://github.com/o/r/commit/fedcba9)."),
                    ],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T1", "T2", "T3", "T4"])
        self.assertEqual(len(res["createdComments"]), 1)
        audit = res["createdComments"][0]
        self.assertIn("<!-- cellevox-resolve-review-threads -->\n### Review thread resolution", audit)
        self.assertIn("Resolved 4 bot review threads", audit)
        self.assertIn(f"<!-- resolved:T1:{sha1} -->", audit)
        self.assertIn(f"<!-- resolved:T4:{sha4} -->", audit)

    def test_manual_disposition_including_formatted_and_inline_backticks_overrides_fix(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        manual_replies = [
            ("T_DEFER_LATER", "Deferred to #88 — reverting approach"),
            ("T_NA_LATER", "Not applicable: false positive"),
            ("T_LIST_DEFER", "- Deferred to #9"),
            ("T_BOLD_DEFER", "**Deferred to #9**"),
            ("T_CODE_DEFER", "`Deferred to #9`"),
            ("T_COLON_DEFER", "Deferred: #9"),
            ("T_LIST_NA", "- Not applicable: x"),
            ("T_INLINE_TRIPLE_BT", "```foo()``` still breaks\nDeferred to #9"),
        ]
        threads = [
            {
                "id": tid,
                "path": "src/a.cpp",
                "comments": [
                    _bot_comment("Finding"),
                    _human_comment("Fixed in abcdef1"),
                    _human_comment(reply),
                ],
            }
            for tid, reply in manual_replies
        ]
        threads.append({
            "id": "T_SAME_COMMENT_WALKBACK",
            "path": "src/a.cpp",
            "comments": [
                _bot_comment("Finding"),
                _human_comment("Fixed in abcdef1\nActually no.\nDeferred to #91"),
            ],
        })
        res = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/a.cpp"}]},
            "threads": threads,
        })
        self.assertEqual(res["resolvedThreadIds"], [])
        self.assertEqual(res["createdComments"], [])

    def test_ignores_unanchored_prose_quotes_code_html_comments_initial_bot_and_untrusted(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        res = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/a.cpp"}]},
            "threads": [
                {
                    "id": "T_PROSE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("This was not fixed in abcdef1 yet."),
                    ],
                },
                {
                    "id": "T_QUOTE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("> Fixed in abcdef1\nStill investigating."),
                    ],
                },
                {
                    "id": "T_LAZY_QUOTE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("> someone wrote:\nFixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_FENCE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Example:\n```\nFixed in abcdef1\n```"),
                    ],
                },
                {
                    "id": "T_INDENTED_CODE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("    Fixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_TAB_CODE",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("\tFixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_HTML_COMMENT",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("<!--\nFixed in abcdef1\n-->\nStill looking."),
                    ],
                },
                {
                    "id": "T_UNCLOSED_HTML_COMMENT",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Notes:\n<!--\nFixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_MULTILINE_CODE_SPAN",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("See `foo\nFixed in abcdef1\nbar` in the logs."),
                    ],
                },
                {
                    "id": "T_BAD_SUFFIX",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Fixed in abcdef1xyz"),
                    ],
                },
                {
                    "id": "T_INITIAL_BOT_COMMENT",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding.\nFixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_BOT_REPLY",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _bot_comment("Fixed in abcdef1"),
                    ],
                },
                {
                    "id": "T_UNTRUSTED_USER",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Fixed in abcdef1", login="stranger", association="NONE"),
                    ],
                },
                {
                    "id": "T_HUMAN_THREAD",
                    "path": "src/a.cpp",
                    "comments": [
                        _human_comment("Human reviewer finding"),
                        _human_comment("Fixed in abcdef1"),
                    ],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], [])

    def test_rejects_merge_commit_citations(self) -> None:
        merge_sha = "aaaaaaa111111111111111111111111111111111"
        res = _run_workflow_script({
            "commits": [merge_sha],
            "commitFiles": {merge_sha: [{"filename": "src/a.cpp"}]},
            "commitParents": {
                merge_sha: [{"sha": "1" * 40}, {"sha": "2" * 40}],
            },
            "threads": [
                {
                    "id": "T_MERGE",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in aaaaaaa")],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], [])
        self.assertTrue(any("merge commit" in m for m in res["logs"]["info"]))

    def test_reopened_thread_not_reclosed_for_same_sha_but_closes_on_new_sha(self) -> None:
        sha1 = "1111111aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        sha2 = "2222222bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
        prior_body = "\n".join([
            "<!-- cellevox-resolve-review-threads -->",
            "### Review thread resolution",
            "",
            "Resolved 2 bot review threads across this PR.",
            "",
            f"- `src/a.cpp` — dxrgrabowski cited `1111111`, which changes this file (2026-11-22T18:00:00.000Z). <!-- resolved:T_REOPEN_SAME:{sha1} -->",
            f"- `src/b.cpp` — dxrgrabowski cited `1111111`, which changes this file (2026-11-22T18:00:00.000Z). <!-- resolved:T_REOPEN_NEW:{sha1} -->",
            "",
            "_Bookkeeping only._",
        ])
        res = _run_workflow_script({
            "commits": [sha1, sha2],
            "commitFiles": {
                sha1: [{"filename": "src/a.cpp"}, {"filename": "src/b.cpp"}],
                sha2: [{"filename": "src/b.cpp"}],
            },
            "issueComments": [
                {"id": 42, "user": {"type": "Bot"}, "body": prior_body},
            ],
            "threads": [
                {
                    "id": "T_REOPEN_SAME",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding A"),
                        _human_comment("Fixed in 1111111"),
                        _human_comment("This is still broken, reopening."),
                    ],
                },
                {
                    "id": "T_REOPEN_NEW",
                    "path": "src/b.cpp",
                    "comments": [
                        _bot_comment("Finding B"),
                        _human_comment("Fixed in 1111111"),
                        _human_comment("Reopening — missed an edge case."),
                        _human_comment("Fixed in 2222222"),
                    ],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T_REOPEN_NEW"])
        self.assertTrue(any("later reopened" in m for m in res["logs"]["info"]))
        self.assertEqual(len(res["updatedComments"]), 1)
        self.assertIn(f"<!-- resolved:T_REOPEN_NEW:{sha2} -->", res["updatedComments"][0]["body"])

    def test_paginates_commits_within_cap_and_fails_closed_above_250_cap(self) -> None:
        # 120 commits across two GraphQL pages (within GitHub's 250-commit cap).
        commits_120 = [f"{i:07x}{'a' * 33}" for i in range(1, 121)]
        target_sha = commits_120[119]
        res = _run_workflow_script({
            "commits": commits_120,
            "commitFiles": {target_sha: [{"filename": "src/page2.cpp"}]},
            "threads": [
                {
                    "id": "T_120",
                    "path": "src/page2.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment(f"Fixed in {target_sha[:7]}"),
                    ],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T_120"])

        # Above 250 commits, GitHub returns 250 nodes with totalCount > 250:
        # workflow must detect the cap and fail closed with a warning.
        commits_250 = [f"{i:07x}{'b' * 33}" for i in range(1, 251)]
        truncated = _run_workflow_script({
            "commits": commits_250,
            "commitsTotalCount": 300,
            "commitFiles": {commits_250[0]: [{"filename": "src/a.cpp"}]},
            "threads": [
                {
                    "id": "T_TRUNC",
                    "path": "src/a.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment(f"Fixed in {commits_250[0][:7]}"),
                    ],
                },
            ],
        })
        self.assertEqual(truncated["resolvedThreadIds"], [])
        self.assertTrue(any("300 commits" in w and "250-commit API cap" in w for w in truncated["logs"]["warning"]))

    def test_paginates_nested_thread_comments_past_100(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        comments = [_bot_comment("Initial finding")]
        comments.extend(_human_comment(f"Discussion {i}") for i in range(105))
        comments.append(_human_comment("Fixed in abcdef1"))

        res = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/long.cpp"}]},
            "threads": [{"id": "T_LONG", "path": "src/long.cpp", "comments": comments}],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T_LONG"])

        # If comment pagination breaks mid-thread, leave open with a warning.
        broken = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/long.cpp"}]},
            "threads": [{"id": "T_LONG", "path": "src/long.cpp", "comments": comments}],
            "dropThreadCommentsPage2": True,
        })
        self.assertEqual(broken["resolvedThreadIds"], [])
        self.assertTrue(any("comment pagination ended unexpectedly" in w for w in broken["logs"]["warning"]))

    def test_paginates_commit_files_past_300_and_warns_at_3000_cap(self) -> None:
        sha_big = "aaaaaaa111111111111111111111111111111111"
        files_350 = [{"filename": f"dir/file_{i}.cpp"} for i in range(350)]
        res = _run_workflow_script({
            "commits": [sha_big],
            "commitFiles": {sha_big: files_350},
            "threads": [
                {
                    "id": "T_349",
                    "path": "dir/file_349.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Fixed in aaaaaaa"),
                    ],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T_349"])
        self.assertEqual(len(res["getCommitCalls"]), 4)

        # At 3000 files, an absent file logs the truncation cap explicitly.
        files_3000 = [{"filename": f"dir/file_{i}.cpp"} for i in range(3000)]
        capped = _run_workflow_script({
            "commits": [sha_big],
            "commitFiles": {sha_big: files_3000},
            "threads": [
                {
                    "id": "T_3001",
                    "path": "dir/file_3001.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Fixed in aaaaaaa"),
                    ],
                },
            ],
        })
        self.assertEqual(capped["resolvedThreadIds"], [])
        self.assertTrue(any("3000-file cap" in w for w in capped["logs"]["warning"]))

    def test_per_thread_api_and_resolve_errors_do_not_drop_audit_or_remaining_threads(self) -> None:
        sha1 = "1111111aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        sha2 = "2222222bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
        sha3 = "3333333ccccccccccccccccccccccccccccccccc"
        res = _run_workflow_script({
            "commits": [sha1, sha2, sha3],
            "commitFiles": {
                sha1: [{"filename": "src/one.cpp"}],
                sha3: [{"filename": "src/three.cpp"}],
            },
            "getCommitErrorShas": [sha2],
            "threads": [
                {
                    "id": "T1",
                    "path": "src/one.cpp",
                    "comments": [_bot_comment("F1"), _human_comment("Fixed in 1111111")],
                },
                {
                    "id": "T2_FAIL",
                    "path": "src/two.cpp",
                    "comments": [_bot_comment("F2"), _human_comment("Fixed in 2222222")],
                },
                {
                    "id": "T3",
                    "path": "src/three.cpp",
                    "comments": [_bot_comment("F3"), _human_comment("Fixed in 3333333")],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T1", "T3"])
        self.assertEqual(len(res["createdComments"]), 1)
        self.assertIn("`src/one.cpp`", res["createdComments"][0])
        self.assertIn("`src/three.cpp`", res["createdComments"][0])
        self.assertTrue(any("simulated 502" in w for w in res["logs"]["warning"]))

        # When every eligible thread fails to resolve (e.g. permission error),
        # log a warning rather than "No thread had a verifiable citation."
        perm_fail = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/one.cpp"}]},
            "resolveErrorIds": ["T1"],
            "threads": [
                {
                    "id": "T1",
                    "path": "src/one.cpp",
                    "comments": [_bot_comment("F1"), _human_comment("Fixed in 1111111")],
                },
            ],
        })
        self.assertEqual(perm_fail["resolvedThreadIds"], [])
        self.assertTrue(any("cannot resolve T1" in w for w in perm_fail["logs"]["warning"]))
        self.assertTrue(any("1 thread error" in w for w in perm_fail["logs"]["warning"]))
        self.assertFalse(any("No thread had a verifiable citation" in m for m in perm_fail["logs"]["info"]))

    def test_ambiguous_or_missing_sha_and_wrong_path_stay_open(self) -> None:
        sha_a = "abcdef1aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
        sha_b = "abcdef1bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
        sha_c = "1111111ccccccccccccccccccccccccccccccccc"
        res = _run_workflow_script({
            "commits": [sha_a, sha_b, sha_c],
            "commitFiles": {
                sha_a: [{"filename": "src/a.cpp"}],
                sha_b: [{"filename": "src/a.cpp"}],
                sha_c: [{"filename": "src/other.cpp"}],
            },
            "threads": [
                {
                    "id": "T_AMBIG",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in abcdef1")],
                },
                {
                    "id": "T_MISSING",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in deadbee")],
                },
                {
                    "id": "T_WRONG_PATH",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in 1111111")],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], [])

    def test_sticky_audit_comment_preserves_prior_resolutions_and_caps_size_with_prior_omitted(self) -> None:
        sha2 = "2222222bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
        prior_entries = [
            f"- `src/file_{i:04d}.cpp` — dxrgrabowski cited `1111111`, which changes this file (2026-11-22T18:00:00.000Z). <!-- resolved:OLD_{i}:{'1' * 40} -->"
            for i in range(600)
        ]
        prior_body = "\n".join([
            "<!-- cellevox-resolve-review-threads -->",
            "### Review thread resolution",
            "",
            "Resolved 607 bot review threads across this PR.",
            "",
            "- … 7 earlier entries omitted at the comment size limit.",
            *prior_entries,
            "",
            "_Bookkeeping only._",
        ])
        res = _run_workflow_script({
            "commits": [sha2],
            "commitFiles": {sha2: [{"filename": "src/newest.cpp"}]},
            "issueComments": [
                {"id": 42, "user": {"type": "Bot"}, "body": prior_body},
            ],
            "threads": [
                {
                    "id": "T_NEW",
                    "path": "src/newest.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in 2222222")],
                },
            ],
        })
        self.assertEqual(res["resolvedThreadIds"], ["T_NEW"])
        self.assertEqual(res["createdComments"], [])
        self.assertEqual(len(res["updatedComments"]), 1)
        updated = res["updatedComments"][0]
        self.assertEqual(updated["comment_id"], 42)
        self.assertLess(len(updated["body"]), 60000)
        self.assertIn("Resolved 608 bot review threads", updated["body"])
        self.assertIn("`src/newest.cpp`", updated["body"])
        self.assertRegex(updated["body"], r"- … \d+ earlier entries omitted at the comment size limit\.")
        # Verify omitted + kept bullet lines == 608.
        omitted_match = re.search(r"- … (\d+) earlier entries omitted", updated["body"])
        assert omitted_match is not None
        kept_count = sum(1 for line in updated["body"].splitlines() if line.startswith("- `"))
        self.assertEqual(int(omitted_match.group(1)) + kept_count, 608)
        # An entry trimmed from visible bullets (OLD_340) must still be
        # preserved in the omitted marker index so manually reopening it does
        # not re-close for the same SHA.
        self.assertNotIn("`src/file_0340.cpp`", updated["body"])
        self.assertIn(f"OLD_340:{'1' * 40}", updated["body"])
        reopen_after_trim = _run_workflow_script({
            "commits": ["1" * 40],
            "commitFiles": {"1" * 40: [{"filename": "src/file_0340.cpp"}]},
            "issueComments": [
                {"id": 42, "user": {"type": "Bot"}, "body": updated["body"]},
            ],
            "threads": [
                {
                    "id": "OLD_340",
                    "path": "src/file_0340.cpp",
                    "comments": [
                        _bot_comment("Finding"),
                        _human_comment("Fixed in 1111111"),
                        _human_comment("Reopening — still fails."),
                    ],
                },
            ],
        })
        self.assertEqual(reopen_after_trim["resolvedThreadIds"], [])
        self.assertTrue(any("later reopened" in m for m in reopen_after_trim["logs"]["info"]))

        # When the prior audit comment had no omitted line yet, trimming starts
        # the omitted count cleanly from 0.
        prior_no_omitted = "\n".join([
            "<!-- cellevox-resolve-review-threads -->",
            "### Review thread resolution",
            "",
            "Resolved 600 bot review threads across this PR.",
            "",
            *prior_entries,
            "",
            "_Bookkeeping only._",
        ])
        first_trim = _run_workflow_script({
            "commits": [sha2],
            "commitFiles": {sha2: [{"filename": "src/newest.cpp"}]},
            "issueComments": [
                {"id": 43, "user": {"type": "Bot"}, "body": prior_no_omitted},
            ],
            "threads": [
                {
                    "id": "T_FIRST_TRIM",
                    "path": "src/newest.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in 2222222")],
                },
            ],
        })
        self.assertEqual(len(first_trim["updatedComments"]), 1)
        body_first = first_trim["updatedComments"][0]["body"]
        self.assertIn("Resolved 601 bot review threads", body_first)
        first_omitted = re.search(r"- … (\d+) earlier entries omitted", body_first)
        assert first_omitted is not None
        first_kept = sum(1 for line in body_first.splitlines() if line.startswith("- `"))
        self.assertEqual(int(first_omitted.group(1)) + first_kept, 601)

    def test_preflight_freshness_aborts_on_force_push_or_concurrent_deferral(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        moved_head = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/a.cpp"}]},
            "livePrOverride": {"isDraft": False, "headRefOid": "9" * 40},
            "threads": [
                {
                    "id": "T_STALE_HEAD",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in abcdef1")],
                },
            ],
        })
        self.assertEqual(moved_head["resolvedThreadIds"], [])
        self.assertTrue(any("PR state changed mid-run" in m for m in moved_head["logs"]["info"]))

        concurrent_defer = _run_workflow_script({
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/a.cpp"}]},
            "liveThreadCommentAppend": {
                "T_RACE_DEFER": [_human_comment("Deferred to #99")],
            },
            "threads": [
                {
                    "id": "T_RACE_DEFER",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in abcdef1")],
                },
            ],
        })
        self.assertEqual(concurrent_defer["resolvedThreadIds"], [])
        self.assertTrue(any("latest disposition changed mid-run" in m for m in concurrent_defer["logs"]["info"]))

    def test_skips_draft_and_fork_prs_and_warns_on_api_failure(self) -> None:
        sha1 = "abcdef1111111111111111111111111111111111"
        base = {
            "owner": "acme",
            "repo": "CellEvoX",
            "commits": [sha1],
            "commitFiles": {sha1: [{"filename": "src/a.cpp"}]},
            "threads": [
                {
                    "id": "T1",
                    "path": "src/a.cpp",
                    "comments": [_bot_comment("Finding"), _human_comment("Fixed in abcdef1")],
                },
            ],
        }
        draft = _run_workflow_script({
            **base,
            "pr": {"draft": True, "head": {"sha": sha1, "repo": {"full_name": "acme/CellEvoX"}}},
        })
        self.assertEqual(draft["resolvedThreadIds"], [])

        fork = _run_workflow_script({
            **base,
            "pr": {"draft": False, "head": {"sha": sha1, "repo": {"full_name": "other/CellEvoX"}}},
        })
        self.assertEqual(fork["resolvedThreadIds"], [])

        deleted_fork = _run_workflow_script({
            **base,
            "pr": {"draft": False, "head": {"sha": sha1, "repo": None}},
        })
        self.assertEqual(deleted_fork["resolvedThreadIds"], [])

        api_fail = _run_workflow_script({**base, "failOnGraphql": True})
        self.assertEqual(api_fail["resolvedThreadIds"], [])
        self.assertTrue(any("simulated GraphQL outage" in w for w in api_fail["logs"]["warning"]))


if __name__ == "__main__":
    unittest.main()
