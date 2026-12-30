DO $$
BEGIN
    CREATE TYPE verdict_status AS ENUM (
        'PENDING',
        'RUNNING',
        'AC',
        'WA',
        'TLE',
        'MLE',
        'RE',
        'CE',
        'IE'
    );
EXCEPTION
    WHEN duplicate_object THEN NULL;
END $$;

CREATE TABLE IF NOT EXISTS problems (
    id SERIAL PRIMARY KEY,
    title TEXT NOT NULL,
    time_limit_ms INT NOT NULL DEFAULT 1000,
    memory_limit_kb INT NOT NULL DEFAULT 65536
);

CREATE TABLE IF NOT EXISTS test_cases (
    id SERIAL PRIMARY KEY,
    problem_id INT NOT NULL REFERENCES problems(id) ON DELETE CASCADE,
    input_data TEXT NOT NULL,
    expected_output TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS submissions (
    id SERIAL PRIMARY KEY,
    problem_id INT NOT NULL REFERENCES problems(id),
    language VARCHAR(16) NOT NULL DEFAULT 'cpp',
    source_code TEXT NOT NULL,
    status verdict_status NOT NULL DEFAULT 'PENDING',
    execution_time_ms INT DEFAULT 0,
    memory_used_kb INT DEFAULT 0,
    compiler_output TEXT,
    created_at TIMESTAMPTZ DEFAULT NOW()
);

CREATE INDEX IF NOT EXISTS idx_submissions_pending
    ON submissions(created_at)
    WHERE status = 'PENDING';

DO $$
DECLARE
    seeded_problem_id INT;
BEGIN
    SELECT id INTO seeded_problem_id
    FROM problems
    WHERE title = 'A + B Problem'
    LIMIT 1;

    IF seeded_problem_id IS NULL THEN
        INSERT INTO problems (title, time_limit_ms, memory_limit_kb)
        VALUES ('A + B Problem', 1000, 32768)
        RETURNING id INTO seeded_problem_id;

        INSERT INTO test_cases (problem_id, input_data, expected_output)
        VALUES
            (seeded_problem_id, '2 3', '5'),
            (seeded_problem_id, '100 250', '350');
    END IF;
END $$;
