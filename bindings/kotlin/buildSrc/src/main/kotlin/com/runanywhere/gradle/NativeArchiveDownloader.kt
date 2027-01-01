package com.runanywhere.gradle

import org.gradle.api.GradleException
import java.io.File
import java.net.HttpURLConnection
import java.net.URI

/**
 * HTTP download helper for [downloadJniLibs] tasks. Extracted from the root
 * build script so behavior (timeouts, retries, 4xx handling) is unit-testable.
 */
class NonRetryableDownloadException(message: String) : GradleException(message)

object NativeArchiveDownloader {
    /** [deadlineMillis] bounds one file across all attempts and backoffs. */
    fun downloadWithTimeouts(url: String, dest: File, deadlineMillis: Long = 10 * 60_000L) {
        val maxAttempts = 3
        val deadline = System.nanoTime() + deadlineMillis * 1_000_000L
        val exceeded = "Download of $url exceeded ${deadlineMillis / 1000}s"

        fun millisLeft() = (deadline - System.nanoTime()) / 1_000_000L

        var lastFailure: Exception? = null
        for (attempt in 1..maxAttempts) {
            dest.delete()
            val timeLeft = millisLeft()
            // Also keeps the timeouts below above 0, which HttpURLConnection reads as "none".
            if (timeLeft <= 0) throw GradleException(exceeded, lastFailure)
            val connection = URI(url).toURL().openConnection() as HttpURLConnection
            connection.connectTimeout = timeLeft.coerceAtMost(30_000L).toInt()
            connection.readTimeout = timeLeft.coerceAtMost(60_000L).toInt()
            connection.instanceFollowRedirects = true
            try {
                val code = connection.responseCode
                if (code in 400..499) throw NonRetryableDownloadException("HTTP $code for $url")
                if (code != 200) throw GradleException("HTTP $code for $url")
                connection.inputStream.use { input ->
                    dest.outputStream().use { output ->
                        val buffer = ByteArray(64 * 1024)
                        while (true) {
                            val read = input.read(buffer)
                            if (read < 0) break
                            if (System.nanoTime() > deadline) throw GradleException(exceeded)
                            output.write(buffer, 0, read)
                        }
                    }
                }
                return
            } catch (e: NonRetryableDownloadException) {
                dest.delete()
                throw e
            } catch (e: Exception) {
                dest.delete()
                lastFailure = e
                val backoffMillis = if (attempt < maxAttempts) 2_000L * attempt else 0L
                if (millisLeft() <= backoffMillis) throw GradleException(exceeded, e)
                Thread.sleep(backoffMillis)
            } finally {
                connection.disconnect()
            }
        }
        throw GradleException("Download failed after $maxAttempts attempts: $url", lastFailure)
    }
}
