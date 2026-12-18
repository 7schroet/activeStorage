/*
 * Copyright (c) 2025 - 2026 Niclas Schroeter
 * All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "rpc_handler.hpp"
#include "as_rpc.hpp"
#include "as_rpc_config_parse.hpp"
#include <algorithm>
#include <cstdint>
#include <fstream>
#include <print>
#include <type_traits>

namespace
{

class SingleOperation
{

public:
  explicit SingleOperation(const as_rpc_config::Operation& config_op,
                           unsigned timestep)
      : reduce_along_dim_{config_op.dims}, infile_{config_op.infile},
        outfile_{config_op.outfile}, dset_name_{config_op.dset},
        timestep_{timestep}, op_{config_op.kernel} {};

  [[nodiscard]] const std::string& infile() const { return infile_; };
  [[nodiscard]] const std::string& dset_name() const { return dset_name_; };

  void dispatch(const as_rpc::ServerEndpoint& server,
                const as_rpc::RemoteProcedures& kernels) const
  {
#ifdef ENABLE_PLUGIN_LOGGING
    std::println(stderr, "---------------------");
    std::println(stderr, "Dispatching:");
    std::println(stderr, "In: {}", infile_);
    std::println(stderr, "Out: {}", outfile_);
    std::println(stderr, "Dset: {}", dset_name_);
    std::println(stderr, "Time: {}", timestep_);
    std::println(stderr, "Op: {}", static_cast<int>(op_));
    std::print(stderr, "Reduction: ");
    for (auto const& el : reduce_along_dim_)
      std::print(stderr, "{}, ", static_cast<int>(el));
    std::println(stderr);
    std::println(stderr, "---------------------");
#endif
    // TODO isocontouring
    const auto search = kernels.find(op_);
    if (search == kernels.end())
      return;

    switch (op_)
    {
    case as_rpc::Kernel::mean:
    case as_rpc::Kernel::max:
    case as_rpc::Kernel::min:
      search->second.on(server)(infile_, outfile_, dset_name_, timestep_,
                                reduce_along_dim_);
      break;
    default:
      throw std::runtime_error("Unknown op in RPC Handler");
    }
  }

private:
  std::vector<char> reduce_along_dim_{};
  std::string infile_{};
  std::string outfile_{};
  std::string dset_name_{};
  unsigned timestep_{};
  as_rpc::Kernel op_{};
};

as_rpc::Engine engine;
as_rpc::ServerEndpoint rpc_server;
as_rpc::RemoteProcedures rpc_kernels;
std::vector<SingleOperation> single_ops{};
as_rpc_config::Operations configured_ops{};

as_rpc::ServerEndpoint find_server()
{
  auto address_file = std::getenv("AS_RPC_SERVER_ADDRESS");
  const std::string server_address =
      as_rpc::get_address_from_file(address_file);
  return as_rpc::connect_to_server(engine, server_address);
}
} // namespace

void parse_as_rpc_config(const std::filesystem::path& path)
{
  std::ifstream in{path};
  configured_ops = as_rpc_config::parse_toml(in);
}

void register_rpc_client()
{
  const std::string client_address =
      as_rpc::protocol_to_string(as_rpc::Protocol::tcp);

  engine = as_rpc::init_engine(client_address, false);
  rpc_kernels = as_rpc::register_kernels_at_client(engine);
  rpc_server = find_server();

  const auto search = rpc_kernels.find(as_rpc::Kernel::hello);
  if (search != rpc_kernels.end())
  {
    search->second.on(rpc_server)();
  }
}

void register_single_operation(std::string_view filename,
                               std::string_view dset_name, unsigned timestep)
{
  for (const auto& op : configured_ops)
  {
    if (filename == op.infile && dset_name == op.dset)
      single_ops.emplace_back(op, timestep);
  }
}

bool dset_is_in_ops(std::string_view filename, std::string_view dset_name)
{
  const auto check = [=](const as_rpc_config::Operation& op)
  { return filename == op.infile && dset_name == op.dset; };
  return std::ranges::any_of(configured_ops, check);
}

void dispatch_operations(std::string_view filename, std::string_view dset_name)
{
  for (auto it = single_ops.begin(); it != single_ops.end();)
  {
    if (it->dset_name() == dset_name && it->infile() == filename)
    {
      it->dispatch(rpc_server, rpc_kernels);
      it = single_ops.erase(it);
    }
    else
    {
      it++;
    }
  }
}

void dispatch_operations(std::string_view filename)
{
  for (auto it = single_ops.begin(); it != single_ops.end();)
  {
    if (it->infile() == filename)
    {
      it->dispatch(rpc_server, rpc_kernels);
      it = single_ops.erase(it);
    }
    else
    {
      it++;
    }
  }
}

template <typename T>
void dispatch_without_staging(std::string_view filename,
                              std::string_view dset_name,
                              const std::vector<T>& data,
                              const std::vector<hsize_t>& dims,
                              unsigned timestep)
{
  for (const auto& op : configured_ops)
  {
    if (filename == op.infile && dset_name == op.dset)
    {
      as_rpc::Kernel bulk_kernel{};

      // TODO isocontouring
      if constexpr (std::is_same_v<T, double>)
        bulk_kernel = as_rpc::Kernel::analyse_doubles;
      else if constexpr (std::is_same_v<T, float>)
        bulk_kernel = as_rpc::Kernel::analyse_floats;
      else
        bulk_kernel = as_rpc::Kernel::analyse_ints;

      const auto search = rpc_kernels.find(bulk_kernel);
      if (search == rpc_kernels.end())
        return;

      switch (op.kernel)
      {
      case as_rpc::Kernel::mean:
      case as_rpc::Kernel::max:
      case as_rpc::Kernel::min:
        search->second.on(rpc_server)(data, dims, op.outfile, timestep, op.dims,
                                      static_cast<std::uint8_t>(op.kernel));
        break;
      default:
        std::println(stderr, "Kernel for bulk operation was not found!");
      }
    }
  }
}

template void dispatch_without_staging(std::string_view filename,
                                       std::string_view dset_name,
                                       const std::vector<double>& data,
                                       const std::vector<hsize_t>& dims,
                                       unsigned int timestep);
template void dispatch_without_staging(std::string_view filename,
                                       std::string_view dset_name,
                                       const std::vector<float>& data,
                                       const std::vector<hsize_t>& dims,
                                       unsigned int timestep);
template void dispatch_without_staging(std::string_view filename,
                                       std::string_view dset_name,
                                       const std::vector<int>& data,
                                       const std::vector<hsize_t>& dims,
                                       unsigned int timestep);
