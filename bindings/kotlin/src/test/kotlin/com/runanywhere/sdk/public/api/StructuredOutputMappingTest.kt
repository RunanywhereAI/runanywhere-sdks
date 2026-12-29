package com.runanywhere.sdk.public.api

import org.junit.Assert.assertEquals
import org.junit.Test

class StructuredOutputMappingTest {
    @Test
    fun schemaPromptDefaultsOnAndPreservesFalse() {
        val schema = JsonSchema(rawJson = "{}")
        assertEquals(true, StructuredOutput(schema).toProto().include_schema_in_prompt)
        assertEquals(false, StructuredOutput(schema, includeSchemaInPrompt = false).toProto().include_schema_in_prompt)
    }
}
