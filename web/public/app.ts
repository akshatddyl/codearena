interface Problem {
  id: number;
  title: string;
  time_limit_ms: number;
  memory_limit_kb: number;
}

interface SubmissionResponse {
  id: number;
  problem_id: number;
  language: string;
  status: string;
  execution_time_ms: number | null;
  memory_used_kb: number | null;
  compiler_output: string | null;
  created_at: string;
}

const problemSelect = document.getElementById('problem') as HTMLSelectElement;
const sourceTextarea = document.getElementById('source') as HTMLTextAreaElement;
const submitButton = document.getElementById('submit') as HTMLButtonElement;
const verdictDiv = document.getElementById('verdict') as HTMLDivElement;
const metricsDiv = document.getElementById('metrics') as HTMLDivElement;
const compilerOutputPre = document.getElementById('compiler-output') as HTMLPreElement;

let pollTimer: number | null = null;

function stopPolling(): void {
  if (pollTimer !== null) {
    window.clearInterval(pollTimer);
    pollTimer = null;
  }
}

function setCompilerOutput(text: string | null): void {
  if (text && text.length > 0) {
    compilerOutputPre.textContent = text;
    compilerOutputPre.hidden = false;
  } else {
    compilerOutputPre.textContent = '';
    compilerOutputPre.hidden = true;
  }
}

function renderError(message: string): void {
  verdictDiv.textContent = 'Error: ' + message;
  metricsDiv.textContent = '';
  setCompilerOutput(null);
}

async function loadProblems(): Promise<void> {
  try {
    const res = await fetch('/api/problems');
    if (!res.ok) {
      throw new Error('HTTP ' + res.status);
    }
    const problems = (await res.json()) as Problem[];
    problemSelect.innerHTML = '';
    for (const p of problems) {
      const option = document.createElement('option');
      option.value = String(p.id);
      option.textContent =
        p.title + ' (' + p.time_limit_ms + ' ms, ' + p.memory_limit_kb + ' KB)';
      problemSelect.appendChild(option);
    }
    if (problems.length === 0) {
      verdictDiv.textContent = 'No problems found.';
    }
  } catch (err) {
    renderError(err instanceof Error ? err.message : String(err));
  }
}

async function pollSubmission(id: number): Promise<void> {
  try {
    const res = await fetch('/api/submissions/' + id);
    if (!res.ok) {
      throw new Error('HTTP ' + res.status);
    }
    const data = (await res.json()) as SubmissionResponse;
    verdictDiv.textContent = 'Submission #' + data.id + ': ' + data.status;

    if (data.status !== 'PENDING' && data.status !== 'RUNNING') {
      stopPolling();
      submitButton.disabled = false;
      const timeMs = data.execution_time_ms ?? 0;
      const memKb = data.memory_used_kb ?? 0;
      metricsDiv.textContent = 'Time: ' + timeMs + ' ms | Memory: ' + memKb + ' KB';
      setCompilerOutput(data.compiler_output);
    } else {
      metricsDiv.textContent = 'Judging...';
      setCompilerOutput(null);
    }
  } catch (err) {
    stopPolling();
    submitButton.disabled = false;
    renderError(err instanceof Error ? err.message : String(err));
  }
}

async function submitCode(): Promise<void> {
  stopPolling();

  const problemId = Number.parseInt(problemSelect.value, 10);
  const sourceCode = sourceTextarea.value;
  if (!Number.isInteger(problemId) || problemId <= 0) {
    renderError('Please select a valid problem.');
    return;
  }
  if (sourceCode.trim().length === 0) {
    renderError('Source code cannot be empty.');
    return;
  }

  submitButton.disabled = true;
  verdictDiv.textContent = 'Submitting...';
  metricsDiv.textContent = '';
  setCompilerOutput(null);

  try {
    const res = await fetch('/api/submissions', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        problem_id: problemId,
        language: 'cpp',
        source_code: sourceCode,
      }),
    });
    if (!res.ok) {
      const errBody = (await res.json().catch(() => ({}))) as { error?: string };
      throw new Error(errBody.error || 'HTTP ' + res.status);
    }
    const created = (await res.json()) as { id: number };
    verdictDiv.textContent = 'Submission #' + created.id + ': PENDING';
    metricsDiv.textContent = 'Waiting for worker...';

    await pollSubmission(created.id);
    if (verdictDiv.textContent?.includes('PENDING') || verdictDiv.textContent?.includes('RUNNING')) {
      pollTimer = window.setInterval(() => {
        void pollSubmission(created.id);
      }, 300);
    }
  } catch (err) {
    stopPolling();
    submitButton.disabled = false;
    renderError(err instanceof Error ? err.message : String(err));
  }
}

submitButton.addEventListener('click', () => {
  void submitCode();
});

void loadProblems();
