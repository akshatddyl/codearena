import cors from 'cors';
import express, { Request, Response } from 'express';
import path from 'path';
import { Pool } from 'pg';

const pool = process.env.DATABASE_URL
  ? new Pool({ connectionString: process.env.DATABASE_URL })
  : new Pool();

const app = express();
app.use(express.json({ limit: '256kb' }));
app.use(cors());
app.use(express.static(path.join(__dirname, 'public')));

app.get('/api/problems', async (_req: Request, res: Response) => {
  try {
    const result = await pool.query(
      'SELECT id, title, time_limit_ms, memory_limit_kb FROM problems ORDER BY id'
    );
    res.json(result.rows);
  } catch (err) {
    console.error('GET /api/problems failed:', err);
    res.status(500).json({ error: 'Database error' });
  }
});

app.post('/api/submissions', async (req: Request, res: Response) => {
  const body = req.body as Record<string, unknown> | undefined;
  if (!body || typeof body !== 'object') {
    res.status(400).json({ error: 'Request body must be a JSON object' });
    return;
  }

  const rawProblemId = body.problem_id;
  const problemId = typeof rawProblemId === 'number' ? rawProblemId : Number.NaN;
  if (!Number.isInteger(problemId) || problemId <= 0) {
    res.status(400).json({ error: 'problem_id must be a positive integer' });
    return;
  }

  const sourceCode = body.source_code;
  if (typeof sourceCode !== 'string' || sourceCode.trim().length === 0) {
    res.status(400).json({ error: 'source_code must be a non-empty string' });
    return;
  }

  const language = body.language === undefined ? 'cpp' : body.language;
  if (language !== 'cpp') {
    res.status(400).json({ error: "language must be 'cpp'" });
    return;
  }

  try {
    const result = await pool.query(
      'INSERT INTO submissions (problem_id, language, source_code) VALUES ($1, $2, $3) RETURNING id',
      [problemId, language, sourceCode]
    );
    res.status(201).json({ id: result.rows[0].id });
  } catch (err) {
    const pgErr = err as { code?: string };
    if (pgErr.code === '23503') {
      res.status(400).json({ error: 'Referenced problem_id does not exist' });
      return;
    }
    console.error('POST /api/submissions failed:', err);
    res.status(500).json({ error: 'Database error' });
  }
});

app.get('/api/submissions/:id', async (req: Request, res: Response) => {
  const rawId = req.params.id;
  if (!/^\d+$/.test(rawId)) {
    res.status(400).json({ error: 'Submission id must be a positive integer' });
    return;
  }
  const submissionId = Number.parseInt(rawId, 10);
  if (!Number.isSafeInteger(submissionId) || submissionId <= 0) {
    res.status(400).json({ error: 'Submission id must be a positive integer' });
    return;
  }

  try {
    const result = await pool.query(
      `SELECT id, problem_id, language, status, execution_time_ms, memory_used_kb, compiler_output, created_at
       FROM submissions
       WHERE id = $1`,
      [submissionId]
    );
    if (result.rows.length === 0) {
      res.status(404).json({ error: 'Submission not found' });
      return;
    }
    res.json(result.rows[0]);
  } catch (err) {
    console.error('GET /api/submissions/:id failed:', err);
    res.status(500).json({ error: 'Database error' });
  }
});

const PORT = Number(process.env.PORT) || 3000;
const server = app.listen(PORT, () => {
  console.log(`Online Judge web server listening on http://localhost:${PORT}`);
});

function shutdown(signal: string): void {
  console.log(`Received ${signal}, shutting down...`);
  server.close(async () => {
    try {
      await pool.end();
    } catch (err) {
      console.error('Error closing database pool:', err);
    }
    process.exit(0);
  });
}

process.on('SIGTERM', () => shutdown('SIGTERM'));
process.on('SIGINT', () => shutdown('SIGINT'));
