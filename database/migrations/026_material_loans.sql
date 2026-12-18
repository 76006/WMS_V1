CREATE TABLE material_loans (
    id INTEGER PRIMARY KEY REFERENCES business_documents(id) DEFERRABLE INITIALLY DEFERRED,
    department TEXT NOT NULL,
    borrower TEXT NOT NULL,
    reason TEXT NOT NULL,
    initial_due_date TEXT NOT NULL,
    due_date TEXT NOT NULL,
    return_document_id INTEGER UNIQUE REFERENCES business_documents(id) DEFERRABLE INITIALLY DEFERRED,
    returner TEXT,
    returned_at TEXT,
    CHECK ((return_document_id IS NULL AND returned_at IS NULL AND returner IS NULL)
        OR (return_document_id IS NOT NULL AND returned_at IS NOT NULL AND returner IS NOT NULL))
);

CREATE INDEX idx_material_loans_due ON material_loans(due_date) WHERE return_document_id IS NULL;

CREATE TABLE material_loan_renewals (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    loan_id INTEGER NOT NULL REFERENCES material_loans(id) DEFERRABLE INITIALLY DEFERRED,
    days INTEGER NOT NULL CHECK (days > 0),
    previous_due_date TEXT NOT NULL,
    new_due_date TEXT NOT NULL,
    created_at TEXT NOT NULL,
    operator_id INTEGER NOT NULL REFERENCES users(id) DEFERRABLE INITIALLY DEFERRED,
    submission_token TEXT NOT NULL UNIQUE
);

CREATE INDEX idx_material_loan_renewals_loan ON material_loan_renewals(loan_id);

CREATE VIEW stock_with_loans AS
SELECT b.*, COALESCE(o.quantity, 0) AS loaned_quantity,
       b.quantity + COALESCE(o.quantity, 0) AS total_quantity
FROM stock_balances b
LEFT JOIN (
    SELECT i.material_id, i.warehouse_id, i.location_id, i.batch_no, SUM(i.quantity) AS quantity
    FROM material_loans l JOIN business_document_items i ON i.document_id = l.id
    WHERE l.return_document_id IS NULL
    GROUP BY i.material_id, i.warehouse_id, i.location_id, i.batch_no
) o ON b.material_id = o.material_id AND b.warehouse_id = o.warehouse_id
   AND b.location_id = o.location_id AND b.batch_no = o.batch_no;

INSERT INTO schema_migrations(version) VALUES (26);
