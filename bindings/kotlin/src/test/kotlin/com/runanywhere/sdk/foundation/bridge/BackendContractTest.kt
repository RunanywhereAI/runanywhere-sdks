/*
 * Copyright 2026 RunAnywhere SDK
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the Android SDK puts on the wire for the control-plane calls it sends
 * itself (device registration and telemetry): URL, method and headers. The core
 * owns the endpoint paths and sends authenticate, refresh and model assignments;
 * core/tests/test_backend_contract.cpp covers those.
 */

package com.runanywhere.sdk.foundation.bridge

import ai.runanywhere.proto.v1.ErrorCategory
import com.runanywhere.sdk.foundation.bridge.extensions.CppBridgeTelemetry
import com.runanywhere.sdk.foundation.errors.SDKException
import com.runanywhere.sdk.public.RunAnywhere
import com.runanywhere.sdk.public.configuration.SDKEnvironment
import com.runanywhere.sdk.public.configuration.SDKInitParams
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockkStatic
import io.mockk.unmockkStatic
import kotlinx.coroutines.runBlocking
import kotlin.test.AfterTest
import kotlin.test.BeforeTest
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNull
import kotlin.test.assertTrue

class BackendContractTest {
    private data class SentRequest(
        val method: String,
        val url: String,
        val headers: Map<String, String>,
    )

    private val sent = mutableListOf<SentRequest>()

    @BeforeTest
    fun setUp() {
        mockkStatic(ADAPTER_FILE)
        every { platformDefaultHeaders() } returns
            listOf(
                "Content-Type" to "application/json",
                "Accept" to "application/json",
                "X-SDK-Client" to "RunAnywhereSDK",
                "X-SDK-Version" to "0.0.0",
            )
        coEvery { platformExecuteHttp(any(), any(), any(), any(), any(), any(), any()) } answers {
            val names = thirdArg<Array<String>>()
            val values = arg<Array<String>>(3)
            sent += SentRequest(firstArg(), secondArg(), names.zip(values).toMap())
            HttpExecutionResult(statusCode = 200, body = "{}".encodeToByteArray())
        }
    }

    @AfterTest
    fun tearDown() {
        HTTPClientAdapter.reset()
        unmockkStatic(ADAPTER_FILE)
    }

    @Test
    fun `keyless telemetry is posted without credentials`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns null
            HTTPClientAdapter.configure(BASE_URL, apiKey = "")

            HTTPClientAdapter.post(TELEMETRY_PATH, "{}", requiresAuth = false)

            val request = sent.single()
            assertEquals("POST", request.method)
            assertEquals(BASE_URL + TELEMETRY_PATH, request.url)
            assertEquals("android", request.headers["X-Platform"])
            assertEquals("application/json", request.headers["Content-Type"])
            assertEquals("RunAnywhereSDK", request.headers["X-SDK-Client"])
            assertFalse("apikey" in request.headers)
            assertFalse("Authorization" in request.headers)
        }

    @Test
    fun `device registration sends the key and the access token in their own headers`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns "jwt-token"
            HTTPClientAdapter.configure(BASE_URL, apiKey = API_KEY)

            HTTPClientAdapter.postRaw(REGISTER_PATH, "{}".encodeToByteArray(), requiresAuth = true)

            val request = sent.single()
            assertEquals("POST", request.method)
            assertEquals(BASE_URL + REGISTER_PATH, request.url)
            assertEquals(API_KEY, request.headers["apikey"])
            assertEquals("Bearer jwt-token", request.headers["Authorization"])
        }

    @Test
    fun `nothing that needs an account is sent without an access token`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns null
            HTTPClientAdapter.configure(BASE_URL, apiKey = API_KEY)

            val error =
                assertFailsWith<SDKException> {
                    HTTPClientAdapter.post(TELEMETRY_PATH, "{}", requiresAuth = true)
                }

            assertEquals(ErrorCategory.ERROR_CATEGORY_AUTH, error.category)
            assertTrue(sent.isEmpty())
        }

    @Test
    fun `a held token is used when there is no current one`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns null
            HTTPClientAdapter.configure(BASE_URL, apiKey = API_KEY)

            HTTPClientAdapter.post(TELEMETRY_PATH, "{}", requiresAuth = true, heldToken = "held-token")

            assertEquals("Bearer held-token", sent.single().headers["Authorization"])
        }

    @Test
    fun `an anonymous batch carries no held token`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns null
            HTTPClientAdapter.configure(BASE_URL, apiKey = "")

            HTTPClientAdapter.post(TELEMETRY_PATH, "{}", requiresAuth = false, heldToken = "held-token")

            assertFalse("Authorization" in sent.single().headers)
        }

    @Test
    fun `a repeated shutdown keeps the held token`() {
        for (token in listOf("held-token", null, "")) {
            CppBridgeTelemetry.holdToken(token)

            assertEquals("held-token", CppBridgeTelemetry.heldToken)
        }

        CppBridgeTelemetry.unregister()

        assertNull(CppBridgeTelemetry.heldToken)
    }

    @Test
    fun `a current token replaces the held one`() =
        runBlocking {
            coEvery { platformResolveAuthToken() } returns "jwt-token"
            HTTPClientAdapter.configure(BASE_URL, apiKey = API_KEY)

            HTTPClientAdapter.post(TELEMETRY_PATH, "{}", requiresAuth = true, heldToken = "held-token")

            assertEquals("Bearer jwt-token", sent.single().headers["Authorization"])
        }

    @Test
    fun `an explicit development URL is kept`() {
        val params =
            RunAnywhere.resolveInitParams(
                apiKey = null,
                baseUrl = "http://10.0.2.2:8000",
                environment = SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT,
            )

        assertEquals("http://10.0.2.2:8000", params.baseURL)
        assertEquals(SDKEnvironment.SDK_ENVIRONMENT_DEVELOPMENT, params.environment)
    }

    @Test
    fun `no key and no URL means keyless development`() {
        val params =
            RunAnywhere.resolveInitParams(
                apiKey = null,
                baseUrl = null,
                environment = SDKEnvironment.SDK_ENVIRONMENT_PRODUCTION,
            )

        assertEquals(SDKInitParams.forDevelopment(), params)
    }

    private companion object {
        const val ADAPTER_FILE = "com.runanywhere.sdk.foundation.bridge.HTTPClientAdapterKt"
        const val BASE_URL = "https://backend.example.test"
        const val API_KEY = "contract-test-api-key"
        const val TELEMETRY_PATH = "/api/v2/sdk/telemetry/llm"
        const val REGISTER_PATH = "/api/v1/devices/register"
    }
}
