#!/usr/bin/env python3
"""Run the actual portal finalized SQL against synthetic in-memory SQLite rows.

Only the PG clock expression is replaced by a fixed clock. No PG/native child,
credentials, files, real records or modified production storage are involved.
"""
import sqlite3
import unittest

import portal_process_smoke as harness


class SyntheticDatabase:
    def __init__(self):
        self.connection = sqlite3.connect(':memory:')
        self.connection.executescript('''
            CREATE TABLE characters(id INTEGER,map_id INTEGER,data_version INTEGER);
            CREATE TABLE character_leases(character_id INTEGER,owner_node INTEGER,
                owner_boot INTEGER,epoch INTEGER,expires_db_ms INTEGER);
            CREATE TABLE transfer_tickets(character_id INTEGER,state INTEGER,
                source_node INTEGER,source_boot INTEGER,source_epoch INTEGER,
                dest_world INTEGER,dest_map INTEGER,dest_region INTEGER,
                claim_node INTEGER,claim_boot INTEGER,claim_epoch INTEGER,
                claimed_db_ms INTEGER,ended_db_ms INTEGER,result_data_version INTEGER,
                issued_db_ms INTEGER);
            INSERT INTO characters VALUES(1,2,7);
            INSERT INTO character_leases VALUES(1,4,400,5,2000);
            INSERT INTO transfer_tickets VALUES(1,2,2,200,3,1,2,1,4,400,5,800,900,7,700);
        ''')

    def query(self, sql):
        return [tuple(str(value) for value in row)
                for row in self.connection.execute(sql.replace(harness.NOW, '1000'))]

    def scalar(self, sql):
        rows = self.query(sql)
        if len(rows) != 1 or len(rows[0]) != 1:
            raise AssertionError('invalid synthetic scalar result')
        return rows[0][0]


class FinalizedOracleTests(unittest.TestCase):
    def test_actual_sql_version_contract(self):
        database = SyntheticDatabase()
        try:
            # seed=7. Equality is a legitimate ordinary save/transfer; neither
            # the current character nor the durable receipt may regress.
            for character, receipt, expected in ((7,7,True),(8,7,True),(8,8,True),
                    (6,7,False),(7,6,False),(6,6,False),(7,8,False)):
                with self.subTest(character=character, receipt=receipt):
                    database.connection.execute('UPDATE characters SET data_version=?', (character,))
                    database.connection.execute('UPDATE transfer_tickets SET result_data_version=?', (receipt,))
                    self.assertEqual(harness.finalized(database, 1, 7), expected)
            database.connection.execute('UPDATE characters SET data_version=7')
            database.connection.execute('UPDATE transfer_tickets SET result_data_version=7')
            database.connection.execute('UPDATE character_leases SET owner_node=2')
            self.assertFalse(harness.finalized(database, 1, 7))
            database.connection.execute('UPDATE character_leases SET owner_node=4')
            database.connection.execute('UPDATE characters SET map_id=1')
            self.assertFalse(harness.finalized(database, 1, 7))
        finally:
            database.connection.close()


if __name__ == '__main__':
    unittest.main()
