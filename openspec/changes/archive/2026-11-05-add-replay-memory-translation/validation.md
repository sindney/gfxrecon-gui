# Memory translation validation

Native replay tests cover driver memory-type differences, explicit policy selection and stable errors for failed allocations. Remapping changes the memory-type index while retaining allocation sizes and address flags. Rebinding can adapt resource bindings where supported. A successful allocation or frame completion alone gives no pixel-parity guarantee. GUI tests cover policy persistence and restoration across sessions.
