/*
 * Copyright 2024 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Functions relating to instrumenting the AWS-SDK-PHP.
 * https://github.com/aws/aws-sdk-php
 */
#include "php_agent.h"
#include "php_call.h"
#include "php_hash.h"
#include "php_wrapper.h"
#include "fw_hooks.h"
#include "fw_support.h"
#include "util_logging.h"
#include "lib_aws_sdk_php.h"

#define PHP_PACKAGE_NAME "aws/aws-sdk-php"

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO /* PHP8.1+ */
/* Service instrumentation only supported above PHP 8.1+*/

/*
 * The partition and region groups accept every partition's regions, see
 * nr_aws_partitions below. The eusc-de region has a four letter prefix.
 */
#define AWS_LAMBDA_ARN_REGEX                                                \
  "(arn:(?<partition>aws[a-zA-Z-]*)?:lambda:)?"                             \
  "((?<region>(eusc-de|[a-z]{2}((-gov)|(-iso([a-z]?)))?)-[a-z]+-\\d{1}):)?" \
  "((?<accountId>\\d{12}):)?"                                               \
  "(function:)?"                                                            \
  "(?<functionName>[a-zA-Z0-9-\\.]+)"                                       \
  "(:(?<qualifier>\\$LATEST|[a-zA-Z0-9-]+))?"

/*
 * The AWS partitions. A region belongs to the partition whose prefix it starts
 * with. "aws" is the default and must stay last: it has no prefix and takes
 * every region that matches none of the others. This follows the logic of the
 * aws-sdk-php PartitionEndpointProvider, which derives the partition from the
 * region and defaults to "aws".
 *
 * Sources: the partitions of aws-sdk-php 3.415.0 (src/data/endpoints.json) and
 * botocore (botocore/data/partitions.json), read on 2026-12-16. The AWS IAM
 * documentation lists only aws, aws-cn and aws-us-gov; the SDKs also list the
 * isolated and sovereign partitions. When AWS adds a partition, add a row
 * here. The dns_suffix and dual_stack_suffix columns are the host suffixes of
 * the partition's service endpoints, see nr_aws_sqs_host_suffix_len.
 *
 * Each prefix ends in a hyphen, so that "us-iso-" does not match "us-isob-".
 */
static const nr_aws_partition_t nr_aws_partitions[] = {
    {.name = "aws-cn",
     .region_prefix = "cn-",
     .dns_suffix = "amazonaws.com.cn",
     .dual_stack_suffix = "api.amazonwebservices.com.cn"},
    {.name = "aws-us-gov",
     .region_prefix = "us-gov-",
     .dns_suffix = "amazonaws.com",
     .dual_stack_suffix = "api.aws"},
    {.name = "aws-iso-b",
     .region_prefix = "us-isob-",
     .dns_suffix = "sc2s.sgov.gov",
     .dual_stack_suffix = "api.aws.scloud"},
    {.name = "aws-iso-e",
     .region_prefix = "eu-isoe-",
     .dns_suffix = "cloud.adc-e.uk",
     .dual_stack_suffix = "api.cloud-aws.adc-e.uk"},
    {.name = "aws-iso-f",
     .region_prefix = "us-isof-",
     .dns_suffix = "csp.hci.ic.gov",
     .dual_stack_suffix = "api.aws.hci.ic.gov"},
    {.name = "aws-iso",
     .region_prefix = "us-iso-",
     .dns_suffix = "c2s.ic.gov",
     .dual_stack_suffix = "api.aws.ic.gov"},
    {.name = "aws-eusc",
     .region_prefix = "eusc-",
     .dns_suffix = "amazonaws.eu",
     .dual_stack_suffix = "api.amazonwebservices.eu"},
    {.name = "aws",
     .region_prefix = NULL,
     .dns_suffix = "amazonaws.com",
     .dual_stack_suffix = "api.aws"},
};
#define NR_AWS_PARTITION_COUNT \
  (sizeof(nr_aws_partitions) / sizeof(nr_aws_partitions[0]))

const nr_aws_partition_t* nr_aws_partition_for_region(const char* region) {
  size_t i;
  const nr_aws_partition_t* default_partition
      = &nr_aws_partitions[NR_AWS_PARTITION_COUNT - 1];

  if (nr_strempty(region)) {
    return default_partition;
  }

  for (i = 0; i < NR_AWS_PARTITION_COUNT; i++) {
    const char* prefix = nr_aws_partitions[i].region_prefix;

    if (NULL != prefix && 0 == nr_strncmp(region, prefix, nr_strlen(prefix))) {
      return &nr_aws_partitions[i];
    }
  }

  return default_partition;
}

const nr_aws_partition_t* nr_aws_partition_by_name(const char* name) {
  size_t i;

  if (nr_strempty(name)) {
    return NULL;
  }

  for (i = 0; i < NR_AWS_PARTITION_COUNT; i++) {
    if (0 == nr_strcmp(name, nr_aws_partitions[i].name)) {
      return &nr_aws_partitions[i];
    }
  }

  return NULL;
}

char* nr_aws_arn_build(const nr_aws_partition_t* partition,
                       const char* service,
                       const char* region,
                       const char* account_id,
                       const char* resource) {
  if (nr_strempty(service) || nr_strempty(region) || nr_strempty(account_id)
      || nr_strempty(resource)) {
    return NULL;
  }

  if (NULL == partition) {
    partition = nr_aws_partition_for_region(region);
  }

  return nr_formatf("arn:%s:%s:%s:%s:%s", partition->name, service, region,
                    account_id, resource);
}

/*
 * Purpose : Check the end of the host of an SQS queue URL.
 *
 * Params  : 1. host, the part of the URL that follows the region and its dot,
 *              e.g. "amazonaws.com/123456789012/my_queue"
 *
 * Returns : The length of the known DNS suffix of any partition at the start
 *           of host, including the slash that must follow it; 0 if host does
 *           not start with one. A host of another domain is not an AWS queue
 *           URL. The suffix is not matched to the partition of the region.
 */
static size_t nr_aws_sqs_host_suffix_len(const char* host) {
  size_t i;

  for (i = 0; i < NR_AWS_PARTITION_COUNT; i++) {
    const char* suffixes[] = {nr_aws_partitions[i].dns_suffix,
                              nr_aws_partitions[i].dual_stack_suffix};
    size_t j;

    for (j = 0; j < sizeof(suffixes) / sizeof(suffixes[0]); j++) {
      size_t len = (size_t)nr_strlen(suffixes[j]);

      /* The slash keeps "amazonaws.com" from matching "amazonaws.com.cn". */
      if (0 == nr_strncmp(host, suffixes[j], (int)len) && '/' == host[len]) {
        return len + 1;
      }
    }
  }

  return 0;
}

/*
 * Note: For Kinesis data streams, see the following for information regarding
 * inputs/outputs 1) underlying AWS API:
 * https://docs.aws.amazon.com/kinesis/latest/APIReference/API_Operations.html
 * 2) aws-sdk-php API:
 * https://docs.aws.amazon.com/aws-sdk-php/v3/api/class-Aws.Kinesis.KinesisClient.html
 *
 * The Kinesis Data Stream ARN is of the format:
 * arn:${Partition}:kinesis:${Region}:${Account}:stream/${StreamName}
 * No partial ARNs are allowed. The aws-sdk-php will throw a fatal error if
 * provided with an incomplete ARN.
 *
 * putRecord/putRecords: input MUST include the StreamName or the StreamARN and
 * MAY include both.
 *
 * getRecords: input MAY include the StreamARN.
 * If the ARN is not included for getRecords, there is no way to infer the ARN.
 *
 * Message params are determined as follows:
 * | Call | Action | DestinationName | DestinationType | Library |
 * | ---  | ---    | ---             | ---             | ---     |
 * | Put Record | `Produce` | Stream Name | `Stream` | `Kinesis` |
 * | Put Records | `Produce` | Stream Name | `Stream` | `Kinesis` |
 * | Get Records | `Consume` | Stream Name | `Stream` | `Kinesis`|
 *
 * Kinesis Data Streams entity relationship requires the following span
 * attributes:
 * - `cloud.platform`: the string `aws_kinesis_data_streams`
 * - `cloud.resource_id`: the ARN for the Kinesis data stream instance.
 */
void nr_lib_aws_sdk_php_kinesis_handle(nr_segment_t* auto_segment,
                                       char* command_name_string,
                                       size_t command_name_len,
                                       NR_EXECUTE_PROTO) {
  char* stream_name_arg_value = NULL;
  char* stream_arn_arg_value = NULL;

  nr_segment_t* message_segment = NULL;

  nr_segment_message_params_t message_params = {
      .library = KINESIS_LIBRARY_NAME,
      .destination_type = NR_MESSAGE_DESTINATION_TYPE_STREAM,
  };
  nr_segment_cloud_attrs_t cloud_attrs = {
      .cloud_platform = AWS_KINESIS_PLATFORM,
  };

  if (NULL == auto_segment) {
    return;
  }

  if (NULL == command_name_string || 0 == command_name_len) {
    return;
  }

#define AWS_COMMAND_IS(CMD) \
  (command_name_len == (sizeof(CMD) - 1) && nr_streq(CMD, command_name_string))

  /* Determine if we instrument this command. */
  if (AWS_COMMAND_IS("putRecord")) {
    message_params.message_action = NR_SPANKIND_PRODUCER;
  } else if (AWS_COMMAND_IS("putRecords")) {
    message_params.message_action = NR_SPANKIND_PRODUCER;
  } else if (AWS_COMMAND_IS("getRecords")) {
    message_params.message_action = NR_SPANKIND_CONSUMER;
  } else {
    /* Nothing to do here so exit. */
    return;
  }
#undef AWS_COMMAND_IS

  /*
   * Linking between APM and Kinesis Data Streams will be done using the
   * following span attributes:
   * - `cloud.platform`: the string `aws_kinesis_data_streams`
   * - `cloud.resource_id`: the ARN for the Kinesis data stream instance.
   */

  /*
   * By this point, it's been determined that this call will be instrumented so
   * only create the segment now, grab the parent segment start time, add our
   * special segment attributes/metrics then close the newly created segment.
   */
  message_segment
      = NR_SEGMENT_START_WITH_PARENT_CONTEXT(NRPRG(txn), auto_segment);
  if (NULL == message_segment) {
    return;
  }
  /* re-use start time from auto_segment started in func_begin */
  message_segment->start_time = auto_segment->start_time;
  cloud_attrs.aws_operation = command_name_string;

  /*
   * Only try to add attributes from the command parameters if there valid
   * return value. This means the sdk validates that the ARN is complete and
   * valid.  It also validates that the StreamName is valid.  If the values are
   * formatted incorrectly, the sdk will throw a fatal error.  For instance, if
   * a partial ARN is passed to the function, the sdk will throw a fatal error.
   * If the values are formatted incorrectly, but unable to resolve to a known
   * StreamName or ARN, the sdk will again throw an error.  This means, if any
   * error occurs,  it's still okay to start/stop the segment, but any
   * parameters passed to the call are suspect and will not be trusted and no
   * attempts should be made to extract or infer any information.
   */

  if (NULL != func_return_value) {
    /*
     * If given both a StreamName and a StreamARN, in the aws-sdk-php, the
     * StreamARN will take precedence if both are present and potentially
     * conflicting. We will do likewise and prioritize information in the
     * StreamARN.
     */
    stream_arn_arg_value = nr_lib_aws_sdk_php_get_command_arg_value(
        AWS_SDK_PHP_KINESISCLIENT_STREAMARN_ARG, NR_EXECUTE_ORIG_ARGS);

    nr_lib_aws_sdk_php_kinesis_set_params_from_stream_arn(
        stream_arn_arg_value, &message_params, &cloud_attrs);

    if (NULL == cloud_attrs.cloud_resource_id) {
      /*
       * We weren't able to get the cloud_resource_id from the StreamARN, let's
       * try to infer it from the StreamName.
       */
      stream_name_arg_value = nr_lib_aws_sdk_php_get_command_arg_value(
          AWS_SDK_PHP_KINESISCLIENT_STREAMNAME_ARG, NR_EXECUTE_ORIG_ARGS);
      /* NOTE: The cloud_attrs.cloud_resource_id must be freed by the caller. */
      nr_lib_aws_sdk_php_kinesis_set_params_from_stream_name(
          stream_name_arg_value, &message_params, &cloud_attrs,
          NR_EXECUTE_ORIG_ARGS);
    }
  }

  /* Add cloud attributes, if available. */
  nr_segment_traces_add_cloud_attributes(message_segment, &cloud_attrs);

  /* Now end the instrumented segment as a message segment. */
  nr_segment_message_end(&message_segment, &message_params);

  /*
   * NOTE: responsible for freeing cloud_attrs->cloud_resource_id ONLY if we
   * inferred it using StreamName.  If we got it from the StreamARN, we don't
   * need to free it as it is pointing to the same memory as
   * stream_arn_arg_value.
   */
  if (cloud_attrs.cloud_resource_id != stream_arn_arg_value) {
    nr_free(cloud_attrs.cloud_resource_id);
  }

  nr_free(stream_arn_arg_value);
  nr_free(stream_name_arg_value);
}

void nr_lib_aws_sdk_php_kinesis_set_params_from_stream_arn(
    char* stream_arn,
    nr_segment_message_params_t* message_params,
    nr_segment_cloud_attrs_t* cloud_attrs) {
  char* destination_name = NULL;

  if (nr_strempty(stream_arn) || NULL == message_params
      || NULL == cloud_attrs) {
    return;
  }

  /*
   * AWS Kinesis Stream ARN has a very specific format.
   * arn:${Partition}:kinesis:${Region}:${Account}:stream/${StreamName}
   * We only need to extract the StreamName.
   *
   * No partial ARNs or invalid ARNS are allowed. The aws-sdk-php will throw a
   * fatal error for anything other than a complete and valid ARN and this
   * function isn't called if an exception occurs. We still do error checking,
   * even though the sdk shouldn't allow it through, and if we are still unable
   * to match what we are looking for, we will not attempt to set any values.
   *
   */

  destination_name = stream_arn;

  /*
   * Find the pattern ':stream/' of the AWS stream ARN that should immediately
   * precede the StreamName.
   */
  destination_name = nr_strstr(destination_name, AWS_STREAMARN_STREAM);
  if (NULL == destination_name) {
    /* Invalid Kinesis stream ARN */
    return;
  }

  /*
   * Move the pointer along. Since we found a valid pattern match moving the
   * pointer beyond that point should be safe and give us either the start of
   * the StreamName or the end of the string.
   */
  destination_name += AWS_STREAMARN_STREAM_LEN;
  if (nr_strempty(destination_name)) {
    /* Malformed stream ARN, we can't decode this. */
    return;
  }

  /*
   * If it's not an empty string, we've found the start of the StreamName and
   * the end of the StreamName goes until the end of the string.
   */

  message_params->destination_name = destination_name;
  cloud_attrs->cloud_resource_id = stream_arn;
}

/* NOTE: caller is responsible for freeing cloud_attrs->cloud_resource_id */
void nr_lib_aws_sdk_php_kinesis_set_params_from_stream_name(
    char* stream_name,
    nr_segment_message_params_t* message_params,
    nr_segment_cloud_attrs_t* cloud_attrs,
    NR_EXECUTE_PROTO) {
  char* region = NULL;
  char* account_id = NULL;
  char* cloud_resource_id = NULL;
  zval* region_zval = NULL;
  zval* this_obj = NR_PHP_USER_FN_THIS();
  zend_class_entry* base_class = NULL;

  if (NULL == message_params || NULL == cloud_attrs) {
    return;
  }

  /*
   * If stream_name is empty or NULL, we can still attempt to get
   * region/accountid
   */
  if (!nr_strempty(stream_name)) {
    message_params->destination_name = stream_name;
  }

  if (!nr_strempty(NRINI(aws_account_id))) {
    account_id = NRINI(aws_account_id);
  }

  if (NULL != execute_data->func && NULL != execute_data->func->common.scope) {
    base_class = execute_data->func->common.scope;
  }
  region_zval = nr_php_get_zval_object_property_with_class(this_obj, base_class,
                                                           "region");
  if (nr_php_is_zval_non_empty_string(region_zval)) {
    region = Z_STRVAL_P(region_zval);
  }
  if (NULL != region && NULL != account_id
      && NULL != message_params->destination_name) {
    char* resource = nr_formatf("stream/%s", stream_name);

    /* NOTE: caller is responsible for freeing cloud_resource_id */
    cloud_resource_id
        = nr_aws_arn_build(NULL, "kinesis", region, account_id, resource);
    nr_free(resource);
  }

  if (NULL == cloud_resource_id) {
    /* If we have a valid ARN, these values are redundant so don't set. */
    cloud_attrs->cloud_account_id = account_id;
    cloud_attrs->cloud_region = region;
  }
  /* NOTE: caller is responsible for freeing cloud_attrs->cloud_resource_id */
  cloud_attrs->cloud_resource_id = cloud_resource_id;
}

/*
* Note: For SQS, the command_arg_array will contain the following arrays seen
below:
//clang-format off
$result = $client->receiveMessage(array(
    // QueueUrl is required
    'QueueUrl' => 'string',
    'AttributeNames' => array('string', ... ),
    'MessageAttributeNames' => array('string', ... ),
    'MaxNumberOfMessages' => integer,
    'VisibilityTimeout' => integer,
    'WaitTimeSeconds' => integer,
));

$result = $client->sendMessage(array(
    // QueueUrl is required
    'QueueUrl' => 'string',
    // MessageBody is required
    'MessageBody' => 'string',
    'DelaySeconds' => integer,
    'MessageAttributes' => array(
        // Associative array of custom 'String' key names
        'String' => array(
            'StringValue' => 'string',
            'BinaryValue' => 'string',
            'StringListValues' => array('string', ... ),
            'BinaryListValues' => array('string', ... ),
            // DataType is required
            'DataType' => 'string',
        ),
        // ... repeated
    ),
));

$result = $client->sendMessageBatch(array(
    // QueueUrl is required
    'QueueUrl' => 'string',
    // Entries is required
    'Entries' => array(
        array(
            // Id is required
            'Id' => 'string',
            // MessageBody is required
            'MessageBody' => 'string',
            'DelaySeconds' => integer,
            'MessageAttributes' => array(
                // Associative array of custom 'String' key names
                'String' => array(
                    'StringValue' => 'string',
                    'BinaryValue' => 'string',
                    'StringListValues' => array('string', ... ),
                    'BinaryListValues' => array('string', ... ),
                    // DataType is required
                    'DataType' => 'string',
                ),
                // ... repeated
            ),
        ),
        // ... repeated
    ),
));

//clang-format on
*/
void nr_lib_aws_sdk_php_sqs_handle(nr_segment_t* auto_segment,
                                   char* command_name_string,
                                   size_t command_name_len,
                                   NR_EXECUTE_PROTO) {
  char* command_arg_value = NULL;
  nr_segment_t* message_segment = NULL;

  nr_segment_message_params_t message_params = {
      .library = SQS_LIBRARY_NAME,
      .destination_type = NR_MESSAGE_DESTINATION_TYPE_QUEUE,
      .messaging_system = AWS_SQS_MESSAGING_SERVICE,
  };
  nr_segment_cloud_attrs_t cloud_attrs = {0};

  if (NULL == auto_segment) {
    return;
  }

  if (NULL == command_name_string || 0 == command_name_len) {
    return;
  }

#define AWS_COMMAND_IS(CMD) \
  (command_name_len == (sizeof(CMD) - 1) && nr_streq(CMD, command_name_string))

  /* Determine if we instrument this command. */
  if (AWS_COMMAND_IS("sendMessageBatch")) {
    message_params.message_action = NR_SPANKIND_PRODUCER;
  } else if (AWS_COMMAND_IS("sendMessage")) {
    message_params.message_action = NR_SPANKIND_PRODUCER;
  } else if (AWS_COMMAND_IS("receiveMessage")) {
    message_params.message_action = NR_SPANKIND_CONSUMER;
  } else {
    /* Nothing to do here so exit. */
    return;
  }
#undef AWS_COMMAND_IS

  /*
   * By this point, it's been determined that this call will be instrumented so
   * only create the segment now, grab the parent segment start time, add our
   * special segment attributes/metrics then close the newly created segment.
   */
  message_segment
      = NR_SEGMENT_START_WITH_PARENT_CONTEXT(NRPRG(txn), auto_segment);
  if (NULL == message_segment) {
    return;
  }
  /* re-use start time from auto_segment started in func_begin */
  message_segment->start_time = auto_segment->start_time;
  cloud_attrs.aws_operation = command_name_string;

  command_arg_value = nr_lib_aws_sdk_php_get_command_arg_value(
      AWS_SDK_PHP_SQSCLIENT_QUEUEURL_ARG, NR_EXECUTE_ORIG_ARGS);

  /*
   * nr_lib_aws_sdk_php_sqs_parse_queueurl requires a modifiable string to
   * populate message_params and cloud_attrs.
   */
  nr_lib_aws_sdk_php_sqs_parse_queueurl(command_arg_value, &message_params,
                                        &cloud_attrs);

  /* Add cloud attributes, if available. */

  nr_segment_traces_add_cloud_attributes(message_segment, &cloud_attrs);

  /* Now end the instrumented segment as a message segment. */
  nr_segment_message_end(&message_segment, &message_params);

  nr_free(command_arg_value);
}

void nr_lib_aws_sdk_php_sqs_parse_queueurl(
    char* sqs_queueurl,
    nr_segment_message_params_t* message_params,
    nr_segment_cloud_attrs_t* cloud_attrs) {
  char* region = NULL;
  char* queue_name = NULL;
  char* account_id = NULL;
  char* queueurl_pointer = NULL;
  size_t prefix_len = 0;
  size_t suffix_len = 0;

  if (NULL == sqs_queueurl || NULL == message_params || NULL == cloud_attrs) {
    return;
  }

  /*
   * AWS QueueUrl has a very specific format.
   * The QueueUrl we are looking for will be of the following format:
   * queueUrl =
   * 'https://sqs.REGION_NAME.amazonaws.com/ACCOUNT_ID_NAME/SQS_QUEUE_NAME'
   * where REGION_NAME, ACCOUNT_ID_NAME, and SQS_QUEUE_NAME are the acutal
   * values such as: queueUrl =
   * 'https://sqs.us-east-2.amazonaws.com/123456789012/my_amazing_queue'
   * The host of a FIPS endpoint starts with 'sqs-fips.' instead of 'sqs.', and
   * the DNS suffix after the region is any known suffix of any partition, e.g.
   * 'amazonaws.com.cn' in China, see nr_aws_partitions. It is not checked
   * against the region.
   * If we are unable to match any part of this, the whole decode is suspect and
   * all values are discarded.
   *
   * Due to the overhead involved in escaping the original buffer, creating a
   * regex, matching a regex, destroying a regex, this method was chosen as a
   * more performant option because it's a very limited pattern.
   */
  queueurl_pointer = sqs_queueurl;

  /*
   * Find the pattern of the AWS queueurl that should immediately precede the
   * region.
   */
  if (0
      == strncmp(queueurl_pointer, AWS_QUEUEURL_PREFIX,
                 AWS_QUEUEURL_PREFIX_LEN)) {
    prefix_len = AWS_QUEUEURL_PREFIX_LEN;
  } else if (0
             == strncmp(queueurl_pointer, AWS_QUEUEURL_FIPS_PREFIX,
                        AWS_QUEUEURL_FIPS_PREFIX_LEN)) {
    prefix_len = AWS_QUEUEURL_FIPS_PREFIX_LEN;
  } else {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  /*
   * Find the start of the region.  It follows the chars of 'https://sqs.' (or
   * 'https://sqs-fips.') and continues until the next '.' It is safe to move
   * the pointer along at this point since we just verified the prefix exists.
   */
  queueurl_pointer += prefix_len;
  if (nr_strempty(queueurl_pointer)) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  region = queueurl_pointer;

  /* Find the end of the region. */
  queueurl_pointer = nr_strchr(queueurl_pointer, '.');
  if (NULL == queueurl_pointer) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }
  *queueurl_pointer = '\0';

  /*
   * Move the pointer along. Again, we found a valid '.' so moving the pointer
   * beyond that point should be safe and give us either more string or the end
   * of the string.
   */
  queueurl_pointer += 1;
  if (nr_strempty(queueurl_pointer)) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  /* Move past the next pattern to find the start of the account id. */
  suffix_len = nr_aws_sqs_host_suffix_len(queueurl_pointer);
  if (0 == suffix_len) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  /*
   * Move the pointer along. Since we found a valid pattern match moving the
   * pointer beyond that point should be safe and give us either more string or
   * the end of the string.
   */
  queueurl_pointer += suffix_len;
  if (nr_strempty(queueurl_pointer)) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  /* If it's not an empty string, we've found the start of the account_id*/
  account_id = queueurl_pointer;

  /* Find the end of account id which goes until the next forward slash. */
  queueurl_pointer = nr_strchr(queueurl_pointer, '/');
  if (NULL == queueurl_pointer) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }
  *queueurl_pointer = '\0';

  /* Move the pointer along. */
  queueurl_pointer += 1;
  if (nr_strempty(queueurl_pointer)) {
    /* Malformed queueurl, we can't decode this. */
    return;
  }

  /* This should be the start of the start of the queuename.*/
  queue_name = queueurl_pointer;

  /*
   * Almost done. At this point, the string should only have queue name left.
   * Let's check if there's another slash, if it isn't followed by empty string,
   * the queueurl is malformed.
   */
  queueurl_pointer = nr_strchr(queueurl_pointer, '/');
  if (NULL != queueurl_pointer) {
    *queueurl_pointer = '\0';
    /* Let's check if it's followed by empty string */
    *queueurl_pointer += 1;
    if (!nr_strempty(queueurl_pointer)) {
      /* Malformed queueurl, we can't decode this. */
      return;
    }
  }

  /*
   * SQS entity relationship requires: messaging.system, cloud.region,
   * cloud.account.id, messaging.destination.name
   */
  message_params->destination_name = queue_name;
  cloud_attrs->cloud_account_id = account_id;
  cloud_attrs->cloud_region = region;
}

void nr_lib_aws_sdk_php_lambda_handle(nr_segment_t* auto_segment,
                                      char* command_name_string,
                                      size_t command_name_len,
                                      NR_EXECUTE_PROTO) {
  nr_segment_t* external_segment = NULL;
  zval** retval_ptr = NR_GET_RETURN_VALUE_PTR;

  nr_segment_cloud_attrs_t cloud_attrs = {.cloud_platform = "aws_lambda"};

  if (NULL == auto_segment) {
    return;
  }

  if (NULL == command_name_string || 0 == command_name_len) {
    return;
  }

  if (NULL == *retval_ptr) {
    /* Do not instrument when an exception has happened */
    return;
  }

#define AWS_COMMAND_IS(CMD) \
  (command_name_len == (sizeof(CMD) - 1) && nr_streq(CMD, command_name_string))

  /* Determine if we instrument this command. */
  if (AWS_COMMAND_IS("invoke")) {
    /* reconstruct the ARN */
    nr_aws_sdk_lambda_client_invoke_parse_args(NR_EXECUTE_ORIG_ARGS,
                                               &cloud_attrs);
  } else {
    return;
  }
#undef AWS_COMMAND_IS

  /*
   * By this point, it's been determined that this call will be instrumented so
   * only create the segment now, grab the parent segment start time, add our
   * special segment attributes/metrics then close the newly created segment.
   */
  external_segment
      = NR_SEGMENT_START_WITH_PARENT_CONTEXT(NRPRG(txn), auto_segment);
  if (NULL == external_segment) {
    nr_free(cloud_attrs.cloud_resource_id);
    return;
  }
  /* re-use start time from auto_segment started in func_begin */
  external_segment->start_time = auto_segment->start_time;
  cloud_attrs.aws_operation = command_name_string;

  /* end the segment */
  nr_segment_traces_add_cloud_attributes(external_segment, &cloud_attrs);
  nr_segment_external_params_t external_params = {.library = "aws_sdk"};
  zval* data = nr_php_get_zval_object_property(*retval_ptr, "data");
  if (nr_php_is_zval_valid_array(data)) {
    zval* status_code = nr_php_zend_hash_find(Z_ARRVAL_P(data), "StatusCode");
    if (nr_php_is_zval_valid_integer(status_code)) {
      external_params.status = Z_LVAL_P(status_code);
    }
    zval* metadata = nr_php_zend_hash_find(Z_ARRVAL_P(data), "@metadata");
    if (NULL != metadata && IS_REFERENCE == Z_TYPE_P(metadata)) {
      metadata = Z_REFVAL_P(metadata);
    }
    if (nr_php_is_zval_valid_array(metadata)) {
      zval* uri = nr_php_zend_hash_find(Z_ARRVAL_P(metadata), "effectiveUri");
      if (nr_php_is_zval_non_empty_string(uri)) {
        external_params.uri = Z_STRVAL_P(uri);
      }
    }
  }
  nr_segment_external_end(&external_segment, &external_params);
  nr_free(cloud_attrs.cloud_resource_id);
}

/* The compiled regex that parses Lambda function names and ARNs. MINIT
 * compiles it and MSHUTDOWN destroys it, each time while no request thread
 * runs (FrankenPHP can run both again; see
 * nr_php_populate_frankenphp_process_globals). Requests only read it, and PCRE
 * does not alter a compiled pattern while matching, so under ZTS the threads
 * share it without a lock.
 */
static nr_regex_t* aws_arn_regex;

void nr_aws_sdk_minit(void) {
  /* Normally NULL here: MSHUTDOWN destroys it before MINIT runs again. */
  nr_regex_destroy(&aws_arn_regex);
  aws_arn_regex = nr_regex_create(AWS_LAMBDA_ARN_REGEX, 0, 0);
}

void nr_aws_sdk_mshutdown(void) {
  nr_regex_destroy(&aws_arn_regex);
}

void nr_aws_sdk_lambda_client_invoke_parse_args(
    NR_EXECUTE_PROTO,
    nr_segment_cloud_attrs_t* cloud_attrs) {
  zval* call_args = nr_php_get_user_func_arg(2, NR_EXECUTE_ORIG_ARGS);
  zval* this_obj = NR_PHP_USER_FN_THIS();
  char* arn = NULL;
  char* function_name = NULL;
  char* region = NULL;
  zval* region_zval = NULL;
  char* qualifier = NULL;
  char* accountID = NULL;
  char* partition_name = NULL;
  const nr_aws_partition_t* partition = NULL;
  bool using_account_id_ini = false;

  /* verify arguments */
  if (!nr_php_is_zval_valid_array(call_args)) {
    return;
  }
  zval* lambda_args = nr_php_zend_hash_index_find(Z_ARRVAL_P(call_args), 0);
  if (!nr_php_is_zval_valid_array(lambda_args)) {
    return;
  }
  zval* lambda_name
      = nr_php_zend_hash_find(Z_ARRVAL_P(lambda_args), "FunctionName");
  if (!nr_php_is_zval_non_empty_string(lambda_name)) {
    return;
  }

  /* Compiled in MINIT; NULL only if that failed. */
  if (NULL == aws_arn_regex) {
    return;
  }

  /* Extract all information possible from the passed lambda name via regex */
  nr_regex_substrings_t* matches = nr_regex_match_capture(
      aws_arn_regex, Z_STRVAL_P(lambda_name), Z_STRLEN_P(lambda_name));
  function_name = nr_regex_substrings_get_named(matches, "functionName");
  accountID = nr_regex_substrings_get_named(matches, "accountId");
  region = nr_regex_substrings_get_named(matches, "region");
  qualifier = nr_regex_substrings_get_named(matches, "qualifier");
  partition_name = nr_regex_substrings_get_named(matches, "partition");

  /* supplement missing information with API calls */
  if (nr_strempty(function_name)) {
    /*
     * Cannot get the needed data. Function name is required in the
     * argument, so this won't happen in normal operation
     */
    nr_free(function_name);
    nr_free(accountID);
    nr_free(region);
    nr_free(qualifier);
    nr_free(partition_name);
    nr_regex_substrings_destroy(&matches);
    return;
  }
  if (nr_strempty(accountID)) {
    nr_free(accountID);
    accountID = NRINI(aws_account_id);
    using_account_id_ini = true;
  }
  if (nr_strempty(region)) {
    zend_class_entry* base_class = NULL;
    if (NULL != execute_data->func
        && NULL != execute_data->func->common.scope) {
      base_class = execute_data->func->common.scope;
    }
    region_zval = nr_php_get_zval_object_property_with_class(
        this_obj, base_class, "region");
    if (nr_php_is_zval_valid_string(region_zval)) {
      /*
       * In this case, region is likely to be NULL, but could be an empty
       * string instead, so we must free
       */
      nr_free(region);
      region = Z_STRVAL_P(region_zval);
    }
  }

  if (!nr_strempty(accountID) && !nr_strempty(region)) {
    char* resource = NULL;

    /*
     * The partition of an ARN in the argument is used if it is a known one,
     * otherwise it follows from the region.
     */
    partition = nr_aws_partition_by_name(partition_name);
    if (NULL == partition) {
      partition = nr_aws_partition_for_region(region);
    }

    /* construct the ARN */
    if (!nr_strempty(qualifier)) {
      resource = nr_formatf("function:%s:%s", function_name, qualifier);
    } else {
      resource = nr_formatf("function:%s", function_name);
    }
    arn = nr_aws_arn_build(partition, "lambda", region, accountID, resource);
    nr_free(resource);

    /* Attach the ARN */
    cloud_attrs->cloud_resource_id = arn;
  }

  nr_regex_substrings_destroy(&matches);
  nr_free(partition_name);
  nr_free(function_name);
  if (!using_account_id_ini) {
    nr_free(accountID);
  }
  /* if region_zval is a valid string, we have already freed region */
  if (!nr_php_is_zval_valid_string(region_zval)) {
    nr_free(region);
  }
  nr_free(qualifier);
}

char* nr_lib_aws_sdk_php_get_command_arg_value(char* command_arg_name,
                                               NR_EXECUTE_PROTO) {
  zval* param_array = NULL;
  zval* command_arg_array = NULL;
  char* command_arg_value = NULL;

  if (NULL == command_arg_name) {
    return NULL;
  }
  /* To extract the Aws/AwsClient::__call $argument, we get the second arg. */
  param_array = nr_php_arg_get(2, NR_EXECUTE_ORIG_ARGS);

  if (nr_php_is_zval_valid_array(param_array)) {
    /* The first element in param_array is an array of parameters. */
    command_arg_array = nr_php_zend_hash_index_find(Z_ARRVAL_P(param_array), 0);
    if (nr_php_is_zval_valid_array(command_arg_array)) {
      zval* queueurl_arg = nr_php_zend_hash_find(Z_ARRVAL_P(command_arg_array),
                                                 command_arg_name);

      if (nr_php_is_zval_non_empty_string(queueurl_arg)) {
        command_arg_value = nr_strdup(Z_STRVAL_P(queueurl_arg));
      }
    }
  }

  nr_php_arg_release(&param_array);
  return command_arg_value;
}

void nr_lib_aws_sdk_php_dynamodb_set_params(
    nr_segment_datastore_params_t* datastore_params,
    nr_segment_cloud_attrs_t* cloud_attrs,
    NR_EXECUTE_PROTO) {
  zval* endpoint_zval = NULL;
  zval* region_zval = NULL;
  zval* host_zval = NULL;
  zval* port_zval = NULL;
  zval* this_obj = NULL;
  zend_function* func = NULL;
  zend_class_entry* base_class = NULL;
  char* table_name = NULL;
  char* account_id = NULL;

  if (NULL == datastore_params || NULL == cloud_attrs) {
    return;
  }

  this_obj = NR_PHP_USER_FN_THIS();
  func = nr_php_execute_function(NR_EXECUTE_ORIG_ARGS);

  if (NULL == this_obj || NULL == func) {
    return;
  }

  if (NULL != func->common.scope) {
    base_class = func->common.scope;

    region_zval = nr_php_get_zval_object_property_with_class(
        this_obj, base_class, "region");
    if (nr_php_is_zval_non_empty_string(region_zval)) {
      cloud_attrs->cloud_region = Z_STRVAL_P(region_zval);
    }

    endpoint_zval = nr_php_get_zval_object_property_with_class(
        this_obj, base_class, "endpoint");
    if (nr_php_is_zval_valid_object(endpoint_zval)) {
      host_zval = nr_php_get_zval_object_property(endpoint_zval, "host");
      if (nr_php_is_zval_non_empty_string(host_zval)) {
        datastore_params->instance->host = Z_STRVAL_P(host_zval);

        /* Only try to get a port if we have a valid host. */
        port_zval = nr_php_get_zval_object_property(endpoint_zval, "port");
        if (nr_php_is_zval_valid_integer(port_zval)) {
          /* Must be freed by caller */
          datastore_params->instance->port_path_or_id
              = nr_formatf(NR_INT64_FMT, Z_LVAL_P(port_zval));
        } else {
          /* In case where host was found but port was not, spec says return
           * unknown for port. */
          datastore_params->instance->port_path_or_id = nr_strdup("unknown");
        }
      }
    }
  }
  if (NULL == datastore_params->instance->host) {
    /* Unable to retrieve the endpoint, go with AWS defaults. */
    datastore_params->instance->host = AWS_SDK_PHP_DYNAMODBCLIENT_DEFAULT_HOST;
    /* Need to strdup because the calling function will free it. */
    datastore_params->instance->port_path_or_id
        = nr_strdup(AWS_SDK_PHP_DYNAMODBCLIENT_DEFAULT_PORT);
  }

  table_name = nr_lib_aws_sdk_php_get_command_arg_value(
      AWS_SDK_PHP_DYNAMODBCLIENT_TABLENAME_ARG, NR_EXECUTE_ORIG_ARGS);
  if (!nr_strempty(table_name)) {
    /* Must be freed by caller */
    datastore_params->collection = table_name;
  }
  if (!nr_strempty(NRINI(aws_account_id))) {
    account_id = NRINI(aws_account_id);
  }

  if (NULL != datastore_params->collection && NULL != account_id
      && NULL != cloud_attrs->cloud_region) {
    char* resource = nr_formatf("table/%s", datastore_params->collection);

    /* Must be freed by caller */
    cloud_attrs->cloud_resource_id = nr_aws_arn_build(
        NULL, "dynamodb", cloud_attrs->cloud_region, account_id, resource);
    nr_free(resource);
  }
}

void nr_lib_aws_sdk_php_dynamodb_handle(nr_segment_t* auto_segment,
                                        char* command_name_string,
                                        size_t command_name_len,
                                        NR_EXECUTE_PROTO) {
  nr_segment_t* datastore_segment = NULL;
  nr_segment_cloud_attrs_t cloud_attrs = {0};
  nr_datastore_instance_t instance = {0};
  nr_segment_datastore_params_t datastore_params = {
    .db_system = AWS_SDK_PHP_DYNAMODBCLIENT_DATASTORE_SYSTEM,
    .datastore = {
      .type = NR_DATASTORE_DYNAMODB,
    },
    .instance = &instance,
    .callbacks = {
      .backtrace = nr_php_backtrace_callback,
    },
  };
  if (NULL == auto_segment) {
    return;
  }

  if (NULL == command_name_string || 0 == command_name_len) {
    return;
  }

#define AWS_COMMAND_IS(CMD) \
  (command_name_len == (sizeof(CMD) - 1) && nr_streq(CMD, command_name_string))

  /* Determine if we instrument this command. */
  if (AWS_COMMAND_IS("createTable")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_CREATE_TABLE;
  } else if (AWS_COMMAND_IS("deleteItem")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_DELETE_ITEM;
  } else if (AWS_COMMAND_IS("deleteTable")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_DELETE_TABLE;
  } else if (AWS_COMMAND_IS("getItem")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_GET_ITEM;
  } else if (AWS_COMMAND_IS("putItem")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_PUT_ITEM;
  } else if (AWS_COMMAND_IS("query")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_QUERY;
  } else if (AWS_COMMAND_IS("scan")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_SCAN;
  } else if (AWS_COMMAND_IS("updateItem")) {
    datastore_params.operation = AWS_SDK_PHP_DYNAMODBCLIENT_UPDATE_ITEM;
  } else {
    /* Nothing to do here so exit. */
    return;
  }
#undef AWS_COMMAND_IS

  /*
   * nr_lib_aws_sdk_php_dynamodb_set_params sets:
   * the cloud_attrs->region and cloud_resource_id(needs to be freed)
   * datastore->instance host and port_path_or_id(needs to be freed)
   * datastore->collection (needs to be freed)
   */
  nr_lib_aws_sdk_php_dynamodb_set_params(&datastore_params, &cloud_attrs,
                                         NR_EXECUTE_ORIG_ARGS);

  /*
   * By this point, the datastore params are decoded, grab the parent segment
   * start time, add the special segment attributes/metrics then close the newly
   * created segment.
   */
  datastore_segment
      = NR_SEGMENT_START_WITH_PARENT_CONTEXT(NRPRG(txn), auto_segment);
  if (NULL != datastore_segment) {
    /* re-use start time from auto_segment started in func_begin */
    datastore_segment->start_time = auto_segment->start_time;
    cloud_attrs.aws_operation = command_name_string;

    /* Add cloud attributes, if available. */
    nr_segment_traces_add_cloud_attributes(datastore_segment, &cloud_attrs);

    /* Now end the instrumented segment as a message segment. */
    nr_segment_datastore_end(&datastore_segment, &datastore_params);
  }
  nr_free(datastore_params.collection);
  nr_free(cloud_attrs.cloud_resource_id);
  nr_free(instance.port_path_or_id);
}

/*
 * For Aws/AwsClient::__call see
 * https://github.com/aws/aws-sdk-php/blob/master/src/AwsClientInterface.php
 * ALL
 * client commands are handled by this function, so it is the start and end of
 * any command. Creates and executes a command for an operation by name.
 * When a class command isn't explicitly created as a function, the __call class
 * handles the invocation.  This means all AWS Client Service commands are
 * handled by this call. Any invocation starts when this function starts, and
 * ends when it ends.  This function decodes the command name, determines the
 * appropriate args, decodes the args, generates a guzzle request to send to the
 * AWS Service, gets the guzzle response from the AWS Service, and bundles that
 * response into an AswResult to return.
 *
 * @param string $name      Name of the command to execute.
 * @param array  $arguments Arguments to pass to the getCommand method.
 *
 * @return ResultInterface
 * @throws \Exception
 */

NR_PHP_WRAPPER(nr_aws_client_call) {
  (void)wraprec;

  zval* command_name = NULL;
  const char* klass = NULL;
  char* command_name_string = NULL;
  char* real_class_and_command = NULL;
  nr_segment_t* segment = NULL;
  zend_class_entry* class_entry = NULL;
  int klass_len = 0;

  class_entry = Z_OBJCE_P(nr_php_execute_scope(execute_data));
  if (NULL == class_entry) {
    goto end;
  }

  klass = nr_php_class_entry_name(class_entry);

  if (NULL == klass) {
    goto end;
  }
  /* Get the arg command_name. */
  command_name = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS);

  if (!nr_php_is_zval_non_empty_string(command_name)) {
    goto end;
  }
  command_name_string = Z_STRVAL_P(command_name);
  klass_len = nr_php_class_entry_name_length(class_entry);

#define AWS_CLASS_IS(KLASS, SHORT_KLASS) \
  (klass_len == (sizeof(KLASS) - 1)      \
   && nr_striendswith(klass, klass_len, SHORT_KLASS, sizeof(SHORT_KLASS) - 1))

  if (AWS_CLASS_IS("Aws\\Sqs\\SqsClient", "SqsClient")) {
    nr_lib_aws_sdk_php_sqs_handle(auto_segment, command_name_string,
                                  Z_STRLEN_P(command_name),
                                  NR_EXECUTE_ORIG_ARGS);
  } else if (AWS_CLASS_IS("Aws\\Lambda\\LambdaClient", "LambdaClient")) {
    nr_lib_aws_sdk_php_lambda_handle(auto_segment, command_name_string,
                                     Z_STRLEN_P(command_name),
                                     NR_EXECUTE_ORIG_ARGS);
  } else if (AWS_CLASS_IS("Aws\\DynamoDb\\DynamoDbClient", "DynamoDbClient")) {
    nr_lib_aws_sdk_php_dynamodb_handle(auto_segment, command_name_string,
                                       Z_STRLEN_P(command_name),
                                       NR_EXECUTE_ORIG_ARGS);
  } else if (AWS_CLASS_IS("Aws\\Kinesis\\KinesisClient", "KinesisClient")) {
    nr_lib_aws_sdk_php_kinesis_handle(auto_segment, command_name_string,
                                      Z_STRLEN_P(command_name),
                                      NR_EXECUTE_ORIG_ARGS);
  }

#undef AWS_CLASS_IS

  /*
   * Since we have klass and command_name, we can give the calling segment
   * a more meaningful name than Aws/AwsClient::__call We can decode it to
   * Aws/CALLING_CLASS_NAME/CALLING_CLASS_CLIENT::CALLING_CLASS_COMMAND
   *
   * EX: Aws\\Sqs\\SqsClient::sendMessage
   */

  if (NULL != auto_segment) {
    real_class_and_command
        = nr_formatf("Custom/%s::%s", klass, command_name_string);
    nr_segment_set_name(auto_segment, real_class_and_command);
    nr_free(real_class_and_command);
  }

end:
  /* Release the command_name. */
  nr_php_arg_release(&command_name);
}
NR_PHP_WRAPPER_END

#endif /* PHP >= 8.1*/
/*
 * In a normal course of events, the following line will always work
 * zend_eval_string("Aws\\Sdk::VERSION;", &retval, "Get AWS Version")
 * By the time we have detected the existence of the aws-sdk-php and with
 * default composer project settings, it is callable even from
 * nr_aws_sdk_php_enable which will automatically load the class if it isn't
 * loaded yet and then evaluate the string. In the rare case that files
 * are not loaded via autoloader and/or have non-default composer classload
 * settings, if the class is not found, PHP 8.2+ will generate an
 * error whenever it cannot find a class which must be caught. Calling this
 * from nr_aws_sdk_php_enable would allow the sdk version value to be set only
 * once. To avoid the VERY unlikely but not impossible fatal error, we need to
 * wrap the call in a try/catch block and make it a lambda so that we avoid
 * fatal errors.
 */
void nr_lib_aws_sdk_php_handle_version() {
  char* version = NULL;
  zval retval;
  int result = FAILURE;

  /*
   * The following block initializes nr_aws_sdk_version to the empty string.
   * If it is able to extract the version, nr_aws_sdk_version is set to that.
   * Nothing is needed in the catch block.
   * The final return will either return a proper version or an empty string.
   */
  result = zend_eval_string(
      "(function() {"
      "     $nr_aws_sdk_version = '';"
      "     try {"
      "          $nr_aws_sdk_version = Aws\\Sdk::VERSION;"
      "     } catch (Throwable $e) {"
      "     }"
      "     return $nr_aws_sdk_version;"
      "})();",
      &retval, "Get nr_aws_sdk_version");

  /* See if we got a non-empty/non-null string for version. */
  if (SUCCESS == result) {
    if (nr_php_is_zval_non_empty_string(&retval)) {
      version = Z_STRVAL(retval);
    }
  }

  if (NRINI(vulnerability_management_package_detection_enabled)) {
    /* Add php package to transaction */
    nr_txn_add_php_package(NRPRG(txn), PHP_PACKAGE_NAME, version);
  }

  nr_txn_suggest_package_supportability_metric(NRPRG(txn), PHP_PACKAGE_NAME,
                                               version);

  zval_dtor(&retval);
}

void nr_lib_aws_sdk_php_add_supportability_service_metric(
    const char* service_name) {
  /* total MAX metric name length per agent-specs */
  char buf[MAX_METRIC_NAME_LEN];
  char* cp = NULL;

  if (nr_strempty(service_name)) {
    return;
  }
  if (NULL == NRPRG(txn)) {
    return;
  }

  cp = buf;
  nr_strcpy(cp, PHP_AWS_SDK_SERVICE_NAME_METRIC_PREFIX);
  cp += PHP_AWS_SDK_SERVICE_NAME_METRIC_PREFIX_LEN - 1;
  nr_strlcpy(cp, service_name, MAX_AWS_SERVICE_NAME_LEN);
  nrm_force_add(NRPRG(txn) ? NRTXN(unscoped_metrics) : 0, buf, 0);
}

/*
 * AwsClient::parseClass
 * This is called from the base AwsClient class for every client associated
 * with a service during client initialization.
 * parseClass already computes the service name for internal use, so we don't
 * need to store it, we just need to snag it from the return value as it goes
 * through the client initialization process.
 */
NR_PHP_WRAPPER(nr_create_aws_service_metric) {
  (void)wraprec;

  zval** ret_val_ptr = NULL;
  ret_val_ptr = NR_GET_RETURN_VALUE_PTR;

  NR_PHP_WRAPPER_CALL;

  if (NULL != ret_val_ptr && nr_php_is_zval_valid_array(*ret_val_ptr)) {
    /* obtain ret_val_ptr[0] which contains the service name */
    zval* service_name
        = nr_php_zend_hash_index_find(Z_ARRVAL_P(*ret_val_ptr), 0);
    if (nr_php_is_zval_non_empty_string(service_name)) {
      nr_lib_aws_sdk_php_add_supportability_service_metric(
          Z_STRVAL_P(service_name));
    }
  }
}
NR_PHP_WRAPPER_END

/*
 * The ideal file to begin immediate detection of the aws-sdk is:
 * aws-sdk-php/src/functions.php
 * Unfortunately, Php8.2+ and composer autoload leads to the
 * file being optimized directly and not loaded.
 *
 * Options considered:
 *
 * 1. for PHP8.2, and only optimizable libraries, when encountering autoload.php
 * files, ask the file what includes it added and check against only the
 * optimizable library. Small overhead incurred when encountering an autoload
 * file, but detects aws-sdk-php immediately before any sdk code executes
 * (changes needed for this are detailed in the original PR)
 * 2. use a file that gets called later and only when AwsClient.php file is
 * called. It's called later and we'll miss some instrumentation, but if we're
 * only ever going to be interested in Client calls anyway, maybe that's ok?
 * Doesn't detect Sdk.php (optimized out) so when customers only use that or
 * when they use it first, we will not instrument it. This only detects when a
 * Client is called to use a service so potentially misses out on other
 * instrumentation and misses out when customers use the aws-sdk-php but use
 * non-SDK way to interact with the service (possibly with redis/memcached).
 * This way is definitely the least complex and lowest overhead and less
 * complexity means lower risk as well.
 * 3. Directly add the wrappers to the hash map. With potentially 50ish clients
 * to wrap, this will add overhead to every hash map lookup. Currently
 * implemented option is 2, use the AwsClient.php as this is our main focus.
 * This means until a call to an Aws/AwsClient function,
 * all calls including aws\sdk calls are ignored.
 *
 * Version detection will be called directly from Aws\Sdk.php
 */
void nr_aws_sdk_php_enable() {
  /*
   * Set the UNKNOWN package first, so it doesn't overwrite what we find with
   * nr_lib_aws_sdk_php_handle_version.
   */
  if (NRINI(vulnerability_management_package_detection_enabled)) {
    nr_txn_add_php_package(NRPRG(txn), PHP_PACKAGE_NAME,
                           PHP_PACKAGE_VERSION_UNKNOWN);
  }

  /* Extract the version for aws-sdk 3+ */
  nr_lib_aws_sdk_php_handle_version();

  /* Called when initializing all Clients */
  nr_php_wrap_user_function(NR_PSTR("Aws\\AwsClient::parseClass"),
                            nr_create_aws_service_metric);

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO /* PHP8.1+ */
  /* We only support instrumentation above PHP 8.1 */
  /* Called when a service command is issued from a Client */
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Aws\\AwsClient::__call"), NULL, nr_aws_client_call,
      nr_aws_client_call);

#endif
}
