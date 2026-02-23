/*
 * iotconnect.c
 *
 *  Created on: Oct 23, 2023
 *      Author: mgilhespie
 */

/* Standard library includes */
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

/* Kernel includes. */
#include "FreeRTOS.h"
#include "task.h"
#include "queue.h"

#include "sys_evt.h"
#include "kvstore.h"
#include "hw_defs.h"
#include <string.h>

#include "lfs.h"
#include "lfs_port.h"

#include "core_http_client.h"
#include "transport_interface.h"

/* Transport interface implementation include header for TLS. */
#include "mbedtls_transport.h"

/* MQTT library includes. */
#include "core_mqtt.h"

/* MQTT agent include. */
#include "core_mqtt_agent.h"
#include "mqtt_agent_task.h"

#include <iotc_mqtt_client.h>

//Iotconnect
#include "iotconnect.h"
#include "iotcl.h"
#include "iotcl_c2d.h"
#include "iotcl_certs.h"
#include "iotcl_cfg.h"
#include "iotcl_log.h"
#include "iotcl_util.h"
#include "iotcl_certs.h"
#include <iotcl_dra_discovery.h>
#include <iotcl_dra_identity.h>
#include <iotcl_dra_url.h>

#include "iotconnect_config.h"
#include "iotc_https_client.h"


/* Constants */
#define HTTPS_PORT				443

#define RESPONSE_BUFFER_SZ		4096
#define METHOD_BUFFER_SZ		256

/* Variables */
static char *response_buffer;
static IotConnectClientConfig config = { 0 };
static IotConnectDeviceClientConfig client_config;

/* Prototypes */
static int run_http_identity(IotConnectConnectionType connection_type, const char *cpid, const char *env,
                             const char *duid);
static int iotconnect_https_request(IotConnectHttpResponse *response,
		const char *host_name, const char *url);
static const char *get_aws_discovery_env( const char *env,
                                          char **allocated_env );

#define AWS_DISCOVERY_PF_QUERY    "pf=aws"


/* @brief   Pre-initialization of SDK's configuration and return pointer to it.
 *
 */
IotConnectClientConfig* iotconnect_sdk_init_and_get_config(void) {
    memset(&config, 0, sizeof(config));
    return &config;
}


/* @brief	This the Initialization os IoTConnect SDK
 *
 */
int iotconnect_sdk_init(IotConnectCustomMQTTConfig *custom_mqtt_config) {
	int ret;
	int status;
    char cpid_buff[6];
	IotclClientConfig iotcl_cfg;

    IOTCL_INFO("iotconnect_sdk_init");

    if (config.cpid == NULL || config.env == NULL || config.duid == NULL) {
    	IOTCL_ERROR(IOTCL_ERR_MISSING_VALUE, "iotconnect_sdk_init failed, config uninitialized");
    	return IOTCL_ERR_MISSING_VALUE;
    }

    if (config.connection_type != IOTC_CT_AWS && config.connection_type != IOTC_CT_AZURE) {
        IOTCL_ERROR(IOTCL_ERR_MISSING_VALUE, "Error: Device configuration is invalid. Must set connection type");
        iotconnect_sdk_deinit();
        return IOTCL_ERR_MISSING_VALUE;
    }


    strncpy(cpid_buff, config.cpid, 5);
    cpid_buff[5] = 0;
    IOTCL_INFO("IOTC: CPID: %s***************************", cpid_buff);
    IOTCL_INFO("IOTC: ENV :  %s\r\n", config.env);
    IOTCL_INFO("IOTC: DUID:  %s\r\n", config.duid);

	memset(&client_config, 0, sizeof(client_config));
	client_config.cfg = &config;


	iotcl_init_client_config(&iotcl_cfg);
	iotcl_cfg.device.cpid = config.cpid;
	iotcl_cfg.device.duid = config.duid;
	iotcl_cfg.device.instance_type = IOTCL_DCT_CUSTOM;
	iotcl_cfg.mqtt_send_cb = iotc_device_client_mqtt_publish;
	iotcl_cfg.events.cmd_cb = config.cmd_cb;
	iotcl_cfg.events.ota_cb = config.ota_cb;

	IOTCL_INFO(" ***** MQTT send cb = %08x", (uintptr_t)iotcl_cfg.mqtt_send_cb);
	
	status = iotcl_init(&iotcl_cfg);

	if (status) {
		IOTCL_ERROR(status, "iotcl_failed to initialize");
		iotconnect_sdk_deinit();
		return status; // called function will print errors
	}

	if (custom_mqtt_config == NULL) {
		PkiObject_t https_ca_cert =
						PKI_OBJ_PEM((const unsigned char *)IOTCL_CERT_GODADDY_SECURE_SERVER_CERTIFICATE_G2, sizeof(IOTCL_CERT_GODADDY_SECURE_SERVER_CERTIFICATE_G2));

		iotconnect_https_init(https_ca_cert);

		if ((ret = run_http_identity(config.connection_type, config.cpid, config.env, config.duid))
				!= 0) {
			IOTCL_ERROR(ret, "Failed to perform http identity");
			return ret;
		}

		IOTCL_INFO("IOTC: Discovery complete");

		client_config.host = iotcl_mqtt_get_config()->host;
		client_config.c2d_topic = iotcl_mqtt_get_config()->sub_c2d;

	} else {
		IOTCL_INFO("IOTC: Using custom config, skipping discovery");

		char *custom_c2d_topic = malloc(
				4 + strlen(iotcl_mqtt_get_config()->client_id) + 4 + 1);

		if (custom_c2d_topic == NULL) {
			IOTCL_ERROR(0, "Unable to allocate memory for custom c2d topic");
			return -1;
		}

		strcpy(custom_c2d_topic, "iot/");
		strcat(custom_c2d_topic, iotcl_mqtt_get_config()->client_id);
		strcat(custom_c2d_topic, "/cmd");

		client_config.host = custom_mqtt_config->host;
		client_config.c2d_topic = custom_c2d_topic;
	}

	client_config.cfg->duid = iotcl_mqtt_get_config()->client_id;
	client_config.auth = &config.auth_info;
	client_config.status_cb = NULL;  // TODO: on_iotconnect_status;
	client_config.cfg->username = iotcl_mqtt_get_config()->username;

	IOTCL_INFO("IOTC: Initializing the mqtt connection");

	ret = iotc_device_client_connect(&client_config);

    if (ret) {
        IOTCL_ERROR(ret, "IOTC: Failed to connect to mqtt server");
    	return ret;
    }
    return ret;
}


/*
 *
 */
void iotconnect_sdk_deinit(void) {
	// TODO: perform any deinitialization
}

static const char *get_aws_discovery_env( const char *env,
                                          char **allocated_env )
{
    const char *query_separator = NULL;
    size_t env_len = 0;
    size_t sep_len = 0;
    size_t pf_len = 0;
    char *env_with_pf = NULL;

    *allocated_env = NULL;

    if( ( env == NULL ) || ( strstr( env, "pf=" ) != NULL ) )
    {
        return env;
    }

    query_separator = ( strchr( env, '?' ) != NULL ) ? "&" : "?";
    env_len = strlen( env );
    sep_len = strlen( query_separator );
    pf_len = strlen( AWS_DISCOVERY_PF_QUERY );

    env_with_pf = malloc( env_len + sep_len + pf_len + 1 );

    if( env_with_pf == NULL )
    {
        IOTCL_WARN( IOTCL_ERR_OUT_OF_MEMORY,
                    "Out of memory while appending '%s' to discovery env. Retrying without it.",
                    AWS_DISCOVERY_PF_QUERY );
        return env;
    }

    memcpy( env_with_pf, env, env_len );
    memcpy( env_with_pf + env_len, query_separator, sep_len );
    memcpy( env_with_pf + env_len + sep_len, AWS_DISCOVERY_PF_QUERY, pf_len );
    env_with_pf[ env_len + sep_len + pf_len ] = '\0';

    *allocated_env = env_with_pf;

    return env_with_pf;
}


/* @brief	Send a discovery and identity HTTP Get request to populate config fields.
 *
 * SEE SOURCES    https://github.com/aws/aws-iot-device-sdk-embedded-C/blob/main/demos/http/http_demo_plaintext/http_demo_plaintext.c
 *
 * Or split into two functions as azure-rtos does
 */
static int run_http_identity(IotConnectConnectionType connection_type, const char *cpid, const char *env,
		const char *duid) {
	IotclDraUrlContext discovery_url = { 0 };
	IotclDraUrlContext identity_url = { 0 };
	IotConnectHttpResponse http_response;
	int status = IOTCL_SUCCESS;

	IOTCL_INFO("IOTC: Performing discovery...");

	response_buffer = malloc(RESPONSE_BUFFER_SZ);

	if (response_buffer == NULL) {
		IOTCL_ERROR(0, "IOTC: Failed to allocate disconvery/sync response buffer");
		return -1;
	}

    switch (connection_type) {
        case IOTC_CT_AWS:
        {
            char *allocated_env = NULL;
            const char *aws_discovery_env = get_aws_discovery_env( env, &allocated_env );
            status = iotcl_dra_discovery_init_url_with_host(
                    &discovery_url,
                    (char *) IOTCONFIG_DISCOVERY_HOST_AWS,
                    cpid,
                    aws_discovery_env);

            if (IOTCL_SUCCESS == status) {
                IOTCL_INFO("Using AWS discovery URL %s\n", iotcl_dra_url_get_url(&discovery_url));
            }

            if( allocated_env != NULL )
            {
                free( allocated_env );
            }
            break;
        }
        case IOTC_CT_AZURE:
            status = iotcl_dra_discovery_init_url_azure(&discovery_url, cpid, env);
            if (IOTCL_SUCCESS == status) {
                IOTCL_INFO("Using Azure discovery URL %s\n", iotcl_dra_url_get_url(&discovery_url));
            }
            break;
        default:
            IOTCL_ERROR(IOTCL_ERR_BAD_VALUE, "Unknown connection type %d\n", connection_type);
            status =  IOTCL_ERR_BAD_VALUE;
    }

    if (status == IOTCL_SUCCESS) {
        // run HTTP GET with your http client with application/json content type
        status = iotconnect_https_request(&http_response, iotcl_dra_url_get_hostname(&discovery_url),
                                          iotcl_dra_url_get_url(&discovery_url));
    }

    if (status == IOTCL_SUCCESS) {
	    // parse the REST API base URL from discovery response
	    status = iotcl_dra_discovery_parse(&identity_url, 0, http_response.data);
    }

    if (status == IOTCL_SUCCESS) {
	    // build the identity API REST url on top of the base URL
	    status = iotcl_dra_identity_build_url(&identity_url, duid);
    }

    if (status == IOTCL_SUCCESS) {
	    char *host_name = iotcl_dra_url_get_hostname(&identity_url);

	    if( host_name == NULL ) {
	    	status = IOTCL_ERR_MISSING_VALUE;
	    	IOTCL_ERROR(status, "Identity URL host was not available after discovery.");
	    } else {
	    	// run HTTP GET with your http client with application/json content type
			status = iotconnect_https_request(&http_response,
					iotcl_dra_url_get_hostname(&identity_url),
					iotcl_dra_url_get_url(&identity_url));
	    }
    }

    if (status == IOTCL_SUCCESS) {
		// pass the body of the response to configure the MQTT library
		status = iotcl_dra_identity_configure_library_mqtt(http_response.data);
    }

	// From here on, iotcl_mqtt_get_config() can be used if discovery/identity succeeded.
	if ((status == IOTCL_SUCCESS) && (connection_type == IOTC_CT_AWS) && iotcl_mqtt_get_config()->username) {
		// workaround for identity returning username for AWS.
		// https://awspoc.iotconnect.io/support-info/2024036163515369
		iotcl_free(iotcl_mqtt_get_config()->username);
		iotcl_mqtt_get_config()->username = NULL;
	}

	iotcl_dra_url_deinit(&discovery_url);
	iotcl_dra_url_deinit(&identity_url);

	if (response_buffer != NULL) {
		free(response_buffer);
	}

	IOTCL_INFO("Printing config");

	iotcl_mqtt_print_config();

	return status;
}


/*
 *
 */
static int iotconnect_https_request(IotConnectHttpResponse *response,
		const char *host_name, const char *url) {

	IOTCL_INFO("iotconnect_https_request\r\n");
	IOTCL_INFO("https url: %s\r\n", url);

	int32_t returnStatus;
	returnStatus = iotc_send_http_request(response, host_name,
			HTTPS_PORT, "GET", url, response_buffer, RESPONSE_BUFFER_SZ);

	IOTCL_INFO("HTTPS RESPONSE: %s\r\n", response_buffer);

	if (returnStatus != HTTPSuccess) {
		IOTCL_ERROR(returnStatus, "Failed the discovery HTTP Get request");
		return -1;
    }

	return 0;
}
